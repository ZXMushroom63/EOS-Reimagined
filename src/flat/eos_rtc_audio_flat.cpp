#include "eos_rtc.h"
#include "eos_rtc_audio.h"
#include "eos_rtc_audio_types.h"

#include "core/runtime.h"
#include "core/stub_completion.h"
#include "core/tracer.h"

#include "gbe/steam_api.h"
#include "gbe/isteamuser.h"
#include "gbe/isteammatchmaking.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace eos_sv_adapter {

// Number of times we look for steam_api64.dll / Steam interfaces before giving up and falling back to regular stubbing.
static constexpr int kMaxSteamMissingChecks = 32;

static std::string get_log_path() {
#ifdef _WIN32
    HMODULE self = nullptr;
    if (GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(&get_log_path),
            &self) && self) {
        char path[MAX_PATH] = {};
        if (GetModuleFileNameA(self, path, MAX_PATH) > 0) {
            std::string full(path);
            size_t slash = full.find_last_of("\\/");
            if (slash != std::string::npos) {
                return full.substr(0, slash + 1) + "eos_steamvoice_adapter.log";
            }
        }
    }
#endif
    return "eos_steamvoice_adapter.log";
}

// --- File Logger ---

class FileLogger {
public:
    static FileLogger& instance() {
        static FileLogger logger;
        return logger;
    }

    void log(const char* level, const char* msg) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!stream_.is_open()) {
            stream_.open(get_log_path(), std::ios::out | std::ios::trunc);
        }
        if (stream_.is_open()) {
            stream_ << "[" << level << "] " << msg << "\n";
            stream_.flush();
        }
    }

    template <typename... Args>
    void logf(const char* level, const char* fmt, Args... args) {
        char buf[1024];
        std::snprintf(buf, sizeof(buf), fmt, args...);
        log(level, buf);
    }

private:
    FileLogger() = default;
    ~FileLogger() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stream_.is_open()) {
            stream_.close();
        }
    }

    std::mutex mutex_;
    std::ofstream stream_;
};

#define SV_LOG_INFO(...)  ::eos_sv_adapter::FileLogger::instance().logf("INFO", __VA_ARGS__)
#define SV_LOG_WARN(...)  ::eos_sv_adapter::FileLogger::instance().logf("WARN", __VA_ARGS__)
#define SV_LOG_ERROR(...) ::eos_sv_adapter::FileLogger::instance().logf("ERROR", __VA_ARGS__)
// --- SteamVoice Runtime Bridge (matched to steam_api64.dll exports + gbe headers) ---

using Fn_GetISteamUser = ISteamUser* (__cdecl*)();
using Fn_GetISteamMatchmaking = ISteamMatchmaking* (__cdecl*)();

using Fn_SteamUser_StartVoiceRecording = void (__cdecl*)(ISteamUser* self);
using Fn_SteamUser_StopVoiceRecording = void (__cdecl*)(ISteamUser* self);
using Fn_SteamUser_GetAvailableVoice = EVoiceResult (__cdecl*)(ISteamUser* self, uint32* pcbCompressed, uint32* pcbUncompressed, uint32 nUncompressedVoiceDesiredSampleRate);
using Fn_SteamUser_GetVoice = EVoiceResult (__cdecl*)(ISteamUser* self, bool bWantCompressed, void* pDestBuffer, uint32 cbDestBufferSize, uint32* nBytesWritten, bool bWantUncompressed, void* pUncompressedDestBuffer, uint32 cbUncompressedDestBufferSize, uint32* nUncompressBytesWritten, uint32 nUncompressedVoiceDesiredSampleRate);
using Fn_SteamUser_DecompressVoice = EVoiceResult (__cdecl*)(ISteamUser* self, const void* pCompressed, uint32 cbCompressed, void* pDestBuffer, uint32 cbDestBufferSize, uint32* nBytesWritten, uint32 nDesiredSampleRate);

// Note: in flat C exports, CSteamID is passed as uint64 (or CSteamID by value on x64).
// Using uint64 matches the flat export ABI on Win64.
using Fn_SteamMM_GetNumLobbyMembers = int (__cdecl*)(ISteamMatchmaking* self, uint64 steamIDLobby);
using Fn_SteamMM_GetLobbyMemberByIndex = uint64 (__cdecl*)(ISteamMatchmaking* self, uint64 steamIDLobby, int iMember);

struct SteamVoiceBridge {
    std::mutex mutex;
    std::atomic<int> missing_checks{0};
    bool permanently_disabled = false;
    bool initialized = false;

#ifdef _WIN32
    HMODULE steam_dll = nullptr;
#endif
    ISteamUser* steam_user = nullptr;
    ISteamMatchmaking* steam_matchmaking = nullptr;

    Fn_SteamUser_StartVoiceRecording start_recording = nullptr;
    Fn_SteamUser_StopVoiceRecording stop_recording = nullptr;
    Fn_SteamUser_GetAvailableVoice get_available_voice = nullptr;
    Fn_SteamUser_GetVoice get_voice = nullptr;
    Fn_SteamUser_DecompressVoice decompress_voice = nullptr;

    Fn_SteamMM_GetNumLobbyMembers get_num_lobby_members = nullptr;
    Fn_SteamMM_GetLobbyMemberByIndex get_lobby_member_by_index = nullptr;

    template <typename T>
    static T resolve(HMODULE mod, const char* primary, const char* fallback = nullptr) {
        FARPROC p = GetProcAddress(mod, primary);
        if (!p && fallback) {
            p = GetProcAddress(mod, fallback);
        }
        return reinterpret_cast<T>(p);
    }

    bool is_available() {
        if (permanently_disabled) {
            return false;
        }
        if (initialized) {
            return true;
        }

        std::lock_guard<std::mutex> lock(mutex);
        if (permanently_disabled) {
            return false;
        }
        if (initialized) {
            return true;
        }

        int checks = ++missing_checks;
#ifdef _WIN32
        HMODULE mod = GetModuleHandleA("steam_api64.dll");
        if (!mod) {
            SV_LOG_WARN("steam_api64.dll not loaded yet (check %d/%d)", checks, kMaxSteamMissingChecks);
            if (checks >= kMaxSteamMissingChecks) {
                permanently_disabled = true;
                SV_LOG_WARN("Reached max missing DLL checks (%d); falling back to regular stubbing", kMaxSteamMissingChecks);
            }
            return false;
        }

        auto get_user = resolve<Fn_GetISteamUser>(mod, "SteamUser", "SteamAPI_SteamUser_v023");
        auto get_mm   = resolve<Fn_GetISteamMatchmaking>(mod, "SteamMatchmaking", "SteamAPI_SteamMatchmaking_v009");

        steam_user = get_user ? get_user() : nullptr;
        steam_matchmaking = get_mm ? get_mm() : nullptr;

        start_recording     = resolve<Fn_SteamUser_StartVoiceRecording>(mod, "SteamAPI_ISteamUser_StartVoiceRecording");
        stop_recording      = resolve<Fn_SteamUser_StopVoiceRecording>(mod, "SteamAPI_ISteamUser_StopVoiceRecording");
        get_available_voice = resolve<Fn_SteamUser_GetAvailableVoice>(mod, "SteamAPI_ISteamUser_GetAvailableVoice");
        get_voice           = resolve<Fn_SteamUser_GetVoice>(mod, "SteamAPI_ISteamUser_GetVoice");
        decompress_voice    = resolve<Fn_SteamUser_DecompressVoice>(mod, "SteamAPI_ISteamUser_DecompressVoice");

        get_num_lobby_members    = resolve<Fn_SteamMM_GetNumLobbyMembers>(mod, "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers");
        get_lobby_member_by_index = resolve<Fn_SteamMM_GetLobbyMemberByIndex>(mod, "SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex");

        char mod_path[MAX_PATH] = {};
        GetModuleFileNameA(mod, mod_path, MAX_PATH);
        SV_LOG_INFO("check %d: dll='%s' user=%p mm=%p start=%p stop=%p",
                    checks, mod_path,
                    static_cast<void*>(steam_user),
                    static_cast<void*>(steam_matchmaking),
                    reinterpret_cast<void*>(start_recording),
                    reinterpret_cast<void*>(stop_recording));

        if (!steam_user || !start_recording || !stop_recording) {
            SV_LOG_WARN("steam_api64.dll present (check %d/%d) but SteamUser/voice exports not yet ready", checks, kMaxSteamMissingChecks);
            if (checks >= kMaxSteamMissingChecks) {
                permanently_disabled = true;
                SV_LOG_WARN("Reached max checks (%d); falling back to regular stubbing", kMaxSteamMissingChecks);
            }
            return false;
        }

        steam_dll = mod;
        initialized = true;
        SV_LOG_INFO("SteamVoice bridge initialized (ISteamUser=%p, ISteamMatchmaking=%p)",
                    static_cast<void*>(steam_user), static_cast<void*>(steam_matchmaking));
        return true;
#else
        (void)checks;
        permanently_disabled = true;
        SV_LOG_WARN("Non-Windows build; steam_api64.dll unavailable, falling back to regular stubbing");
        return false;
#endif
    }

    void set_sending(bool enabled) {
        if (!is_available()) return;
        std::lock_guard<std::mutex> lock(mutex);
        if (enabled) {
            start_recording(steam_user);
            SV_LOG_INFO("SteamVoice StartVoiceRecording");
        } else {
            stop_recording(steam_user);
            SV_LOG_INFO("SteamVoice StopVoiceRecording");
        }
    }

    void log_room_members(const char* room_name) {
        if (!is_available()) return;
        std::lock_guard<std::mutex> lock(mutex);
        if (!steam_matchmaking || !get_num_lobby_members || !get_lobby_member_by_index) {
            SV_LOG_INFO("Room '%s': SteamMatchmaking lobby exports unavailable", room_name ? room_name : "");
            return;
        }

        uint64_t lobby_id = 0;
        if (room_name && std::sscanf(room_name, "%llu", reinterpret_cast<unsigned long long*>(&lobby_id)) == 1 && lobby_id != 0) {
            int count = get_num_lobby_members(steam_matchmaking, lobby_id);
            SV_LOG_INFO("Room/Lobby %llu member count: %d", static_cast<unsigned long long>(lobby_id), count);
            for (int i = 0; i < count; ++i) {
                uint64 member = get_lobby_member_by_index(steam_matchmaking, lobby_id, i);
                SV_LOG_INFO("  Lobby member[%d]: %llu", i, static_cast<unsigned long long>(member));
            }
        } else {
            SV_LOG_INFO("Joined RTC room '%s' (non-numeric lobby ID; SteamVoice active)", room_name ? room_name : "");
        }
    }

    void poll_and_log_voice() {
        if (!is_available() || !get_available_voice || !get_voice) return;
        std::lock_guard<std::mutex> lock(mutex);
        uint32 cb_compressed = 0;
        uint32 cb_uncompressed = 0;
        EVoiceResult res = get_available_voice(steam_user, &cb_compressed, &cb_uncompressed, 24000);
        if (res == k_EVoiceResultOK && cb_compressed > 0) {
            std::vector<uint8> buf(cb_compressed);
            uint32 bytes_written = 0;
            EVoiceResult get_res = get_voice(
                steam_user, true, buf.data(), cb_compressed, &bytes_written,
                false, nullptr, 0, nullptr, 24000);
            SV_LOG_INFO("Captured SteamVoice packet: avail=%u, written=%u, result=%d",
                        static_cast<unsigned>(cb_compressed),
                        static_cast<unsigned>(bytes_written),
                        static_cast<int>(get_res));
        }
    }
};

static SteamVoiceBridge& voice_bridge() {
    static SteamVoiceBridge bridge;
    return bridge;
}

} // namespace eos_sv_adapter

// --- eos_rtc.h ---

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_RTC_AddNotifyDisconnected(EOS_HRTC Handle, const EOS_RTC_AddNotifyDisconnectedOptions* Options, void* ClientData, const EOS_RTC_OnDisconnectedCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_AddNotifyDisconnected", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTC_AddNotifyDisconnected");
    const EOS_NotificationId eosr_id = eosr::stub_add_notification(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTC_DisconnectedCallbackInfo), "RTCDisconnected");
    eosr_trace.returns(eosr::stub_notification_return(eosr_id));
    return eosr_id;
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_RTC_AddNotifyParticipantStatusChanged(EOS_HRTC Handle, const EOS_RTC_AddNotifyParticipantStatusChangedOptions* Options, void* ClientData, const EOS_RTC_OnParticipantStatusChangedCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_AddNotifyParticipantStatusChanged", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTC_AddNotifyParticipantStatusChanged");
    const EOS_NotificationId eosr_id = eosr::stub_add_notification(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTC_ParticipantStatusChangedCallbackInfo), "RTCParticipantStatusChanged");
    eosr_trace.returns(eosr::stub_notification_return(eosr_id));
    return eosr_id;
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_RTC_AddNotifyRoomBeforeJoin(EOS_HRTC Handle, const EOS_RTC_AddNotifyRoomBeforeJoinOptions* Options, void* ClientData, const EOS_RTC_OnRoomBeforeJoinCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_AddNotifyRoomBeforeJoin", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTC_AddNotifyRoomBeforeJoin");
    const EOS_NotificationId eosr_id = eosr::stub_add_notification(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTC_RoomBeforeJoinCallbackInfo), "RTCRoomBeforeJoin");
    eosr_trace.returns(eosr::stub_notification_return(eosr_id));
    return eosr_id;
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_RTC_AddNotifyRoomStatisticsUpdated(EOS_HRTC Handle, const EOS_RTC_AddNotifyRoomStatisticsUpdatedOptions* Options, void* ClientData, const EOS_RTC_OnRoomStatisticsUpdatedCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_AddNotifyRoomStatisticsUpdated", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTC_AddNotifyRoomStatisticsUpdated");
    const EOS_NotificationId eosr_id = eosr::stub_add_notification(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTC_RoomStatisticsUpdatedInfo), "RTCRoomStatisticsUpdated");
    eosr_trace.returns(eosr::stub_notification_return(eosr_id));
    return eosr_id;
}

EOS_DECLARE_FUNC(void) EOS_RTC_BlockParticipant(EOS_HRTC Handle, const EOS_RTC_BlockParticipantOptions* Options, void* ClientData, const EOS_RTC_OnBlockParticipantCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_BlockParticipant", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    SV_LOG_INFO("EOS_RTC_BlockParticipant (blocked=%s)", (Options && Options->bBlocked) ? "true" : "false");
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTC_BlockParticipantCallbackInfo));
}

EOS_DECLARE_FUNC(EOS_HRTCAudio) EOS_RTC_GetAudioInterface(EOS_HRTC Handle) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_GetAudioInterface", 0, eosr::call_mode::sync);
    (void)Handle;
    if (!eos_sv_adapter::voice_bridge().is_available()) {
        SV_LOG_WARN("EOS_RTC_GetAudioInterface -> falling back to NULL");
        eosr_trace.returns(eosr::return_null_handle());
        return NULL;
    }
    static int s_steam_audio_handle_marker = 1;
    EOS_HRTCAudio audio_handle = reinterpret_cast<EOS_HRTCAudio>(&s_steam_audio_handle_marker);
    SV_LOG_INFO("EOS_RTC_GetAudioInterface -> SteamVoice audio handle %p", audio_handle);
    return audio_handle;
}

EOS_DECLARE_FUNC(EOS_HRTCData) EOS_RTC_GetDataInterface(EOS_HRTC Handle) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_GetDataInterface", 0, eosr::call_mode::sync);
    (void)Handle;
    SV_LOG_INFO("EOS_RTC_GetDataInterface -> NULL (stub)");
    eosr_trace.returns(eosr::return_null_handle());
    return NULL;
}

EOS_DECLARE_FUNC(void) EOS_RTC_JoinRoom(EOS_HRTC Handle, const EOS_RTC_JoinRoomOptions* Options, void* ClientData, const EOS_RTC_OnJoinRoomCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_JoinRoom", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    const char* room = (Options && Options->RoomName) ? Options->RoomName : "";
    SV_LOG_INFO("EOS_RTC_JoinRoom (room='%s')", room);
    if (eos_sv_adapter::voice_bridge().is_available()) {
        eos_sv_adapter::voice_bridge().log_room_members(room);
        eos_sv_adapter::voice_bridge().set_sending(true);
    }
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTC_JoinRoomCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_RTC_LeaveRoom(EOS_HRTC Handle, const EOS_RTC_LeaveRoomOptions* Options, void* ClientData, const EOS_RTC_OnLeaveRoomCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_LeaveRoom", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    const char* room = (Options && Options->RoomName) ? Options->RoomName : "";
    SV_LOG_INFO("EOS_RTC_LeaveRoom (room='%s')", room);
    if (eos_sv_adapter::voice_bridge().is_available()) {
        eos_sv_adapter::voice_bridge().set_sending(false);
    }
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTC_LeaveRoomCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_RTC_RemoveNotifyDisconnected(EOS_HRTC Handle, EOS_NotificationId NotificationId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_RemoveNotifyDisconnected", 0, eosr::call_mode::sync);
    (void)Handle;
    SV_LOG_INFO("EOS_RTC_RemoveNotifyDisconnected (id=%llu)", static_cast<unsigned long long>(NotificationId));
    eosr::stub_remove_notification(NotificationId);
}

EOS_DECLARE_FUNC(void) EOS_RTC_RemoveNotifyParticipantStatusChanged(EOS_HRTC Handle, EOS_NotificationId NotificationId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_RemoveNotifyParticipantStatusChanged", 0, eosr::call_mode::sync);
    (void)Handle;
    SV_LOG_INFO("EOS_RTC_RemoveNotifyParticipantStatusChanged (id=%llu)", static_cast<unsigned long long>(NotificationId));
    eosr::stub_remove_notification(NotificationId);
}

EOS_DECLARE_FUNC(void) EOS_RTC_RemoveNotifyRoomBeforeJoin(EOS_HRTC Handle, EOS_NotificationId NotificationId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_RemoveNotifyRoomBeforeJoin", 0, eosr::call_mode::sync);
    (void)Handle;
    SV_LOG_INFO("EOS_RTC_RemoveNotifyRoomBeforeJoin (id=%llu)", static_cast<unsigned long long>(NotificationId));
    eosr::stub_remove_notification(NotificationId);
}

EOS_DECLARE_FUNC(void) EOS_RTC_RemoveNotifyRoomStatisticsUpdated(EOS_HRTC Handle, EOS_NotificationId NotificationId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_RemoveNotifyRoomStatisticsUpdated", 0, eosr::call_mode::sync);
    (void)Handle;
    SV_LOG_INFO("EOS_RTC_RemoveNotifyRoomStatisticsUpdated (id=%llu)", static_cast<unsigned long long>(NotificationId));
    eosr::stub_remove_notification(NotificationId);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_RTC_SetRoomSetting(EOS_HRTC Handle, const EOS_RTC_SetRoomSettingOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_SetRoomSetting", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    const char* name = (Options && Options->SettingName) ? Options->SettingName : "";
    const char* val = (Options && Options->SettingValue) ? Options->SettingValue : "";
    SV_LOG_INFO("EOS_RTC_SetRoomSetting ('%s' = '%s')", name, val);
    if (eos_sv_adapter::voice_bridge().is_available()) {
        SV_LOG_INFO("EOS_RTC_SetRoomSetting -> reporting false success (EOS_Success)");
        return EOS_EResult::EOS_Success;
    }
    eosr_trace.returns(eosr::stub_not_implemented_return());
    return EOS_EResult::EOS_NotImplemented;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_RTC_SetSetting(EOS_HRTC Handle, const EOS_RTC_SetSettingOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTC_SetSetting", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    const char* name = (Options && Options->SettingName) ? Options->SettingName : "";
    const char* val = (Options && Options->SettingValue) ? Options->SettingValue : "";
    SV_LOG_INFO("EOS_RTC_SetSetting ('%s' = '%s')", name, val);
    if (eos_sv_adapter::voice_bridge().is_available()) {
        SV_LOG_INFO("EOS_RTC_SetSetting -> reporting false success (EOS_Success)");
        return EOS_EResult::EOS_Success;
    }
    eosr_trace.returns(eosr::stub_not_implemented_return());
    return EOS_EResult::EOS_NotImplemented;
}

// --- eos_rtc_audio.h ---

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_RTCAudio_AddNotifyAudioBeforeRender(EOS_HRTCAudio Handle, const EOS_RTCAudio_AddNotifyAudioBeforeRenderOptions* Options, void* ClientData, const EOS_RTCAudio_OnAudioBeforeRenderCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_AddNotifyAudioBeforeRender", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_AddNotifyAudioBeforeRender");
    const EOS_NotificationId eosr_id = eosr::stub_add_notification(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_AudioBeforeRenderCallbackInfo), "RTCAudioBeforeRender");
    eosr_trace.returns(eosr::stub_notification_return(eosr_id));
    return eosr_id;
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_RTCAudio_AddNotifyAudioBeforeSend(EOS_HRTCAudio Handle, const EOS_RTCAudio_AddNotifyAudioBeforeSendOptions* Options, void* ClientData, const EOS_RTCAudio_OnAudioBeforeSendCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_AddNotifyAudioBeforeSend", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_AddNotifyAudioBeforeSend");
    const EOS_NotificationId eosr_id = eosr::stub_add_notification(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_AudioBeforeSendCallbackInfo), "RTCAudioBeforeSend");
    eosr_trace.returns(eosr::stub_notification_return(eosr_id));
    return eosr_id;
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_RTCAudio_AddNotifyAudioDevicesChanged(EOS_HRTCAudio Handle, const EOS_RTCAudio_AddNotifyAudioDevicesChangedOptions* Options, void* ClientData, const EOS_RTCAudio_OnAudioDevicesChangedCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_AddNotifyAudioDevicesChanged", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_AddNotifyAudioDevicesChanged");
    const EOS_NotificationId eosr_id = eosr::stub_add_notification(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_AudioDevicesChangedCallbackInfo), "RTCAudioDevicesChanged");
    eosr_trace.returns(eosr::stub_notification_return(eosr_id));
    return eosr_id;
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_RTCAudio_AddNotifyAudioInputState(EOS_HRTCAudio Handle, const EOS_RTCAudio_AddNotifyAudioInputStateOptions* Options, void* ClientData, const EOS_RTCAudio_OnAudioInputStateCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_AddNotifyAudioInputState", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_AddNotifyAudioInputState");
    const EOS_NotificationId eosr_id = eosr::stub_add_notification(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_AudioInputStateCallbackInfo), "RTCAudioInputState");
    eosr_trace.returns(eosr::stub_notification_return(eosr_id));
    return eosr_id;
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_RTCAudio_AddNotifyAudioOutputState(EOS_HRTCAudio Handle, const EOS_RTCAudio_AddNotifyAudioOutputStateOptions* Options, void* ClientData, const EOS_RTCAudio_OnAudioOutputStateCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_AddNotifyAudioOutputState", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_AddNotifyAudioOutputState");
    const EOS_NotificationId eosr_id = eosr::stub_add_notification(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_AudioOutputStateCallbackInfo), "RTCAudioOutputState");
    eosr_trace.returns(eosr::stub_notification_return(eosr_id));
    return eosr_id;
}

EOS_DECLARE_FUNC(EOS_NotificationId) EOS_RTCAudio_AddNotifyParticipantUpdated(EOS_HRTCAudio Handle, const EOS_RTCAudio_AddNotifyParticipantUpdatedOptions* Options, void* ClientData, const EOS_RTCAudio_OnParticipantUpdatedCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_AddNotifyParticipantUpdated", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_AddNotifyParticipantUpdated");
    const EOS_NotificationId eosr_id = eosr::stub_add_notification(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_ParticipantUpdatedCallbackInfo), "RTCAudioParticipantUpdated");
    eosr_trace.returns(eosr::stub_notification_return(eosr_id));
    return eosr_id;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_RTCAudio_CopyInputDeviceInformationByIndex(EOS_HRTCAudio Handle, const EOS_RTCAudio_CopyInputDeviceInformationByIndexOptions* Options, EOS_RTCAudio_InputDeviceInformation ** OutInputDeviceInformation) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_CopyInputDeviceInformationByIndex", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_CopyInputDeviceInformationByIndex");
    if (OutInputDeviceInformation != NULL) { *OutInputDeviceInformation = static_cast<EOS_RTCAudio_InputDeviceInformation *>(0); }
    if (eos_sv_adapter::voice_bridge().is_available()) {
        SV_LOG_INFO("EOS_RTCAudio_CopyInputDeviceInformationByIndex -> reporting false success (EOS_Success)");
        return EOS_EResult::EOS_Success;
    }
    eosr_trace.returns(eosr::stub_not_implemented_return());
    return EOS_EResult::EOS_NotImplemented;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_RTCAudio_CopyOutputDeviceInformationByIndex(EOS_HRTCAudio Handle, const EOS_RTCAudio_CopyOutputDeviceInformationByIndexOptions* Options, EOS_RTCAudio_OutputDeviceInformation ** OutOutputDeviceInformation) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_CopyOutputDeviceInformationByIndex", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_CopyOutputDeviceInformationByIndex");
    if (OutOutputDeviceInformation != NULL) { *OutOutputDeviceInformation = static_cast<EOS_RTCAudio_OutputDeviceInformation *>(0); }
    if (eos_sv_adapter::voice_bridge().is_available()) {
        SV_LOG_INFO("EOS_RTCAudio_CopyOutputDeviceInformationByIndex -> reporting false success (EOS_Success)");
        return EOS_EResult::EOS_Success;
    }
    eosr_trace.returns(eosr::stub_not_implemented_return());
    return EOS_EResult::EOS_NotImplemented;
}

EOS_DECLARE_FUNC(const EOS_RTCAudio_AudioInputDeviceInfo *) EOS_RTCAudio_GetAudioInputDeviceByIndex(EOS_HRTCAudio Handle, const EOS_RTCAudio_GetAudioInputDeviceByIndexOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_GetAudioInputDeviceByIndex", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_GetAudioInputDeviceByIndex");
    eosr_trace.returns(eosr::return_null_handle());
    return NULL;
}

EOS_DECLARE_FUNC(uint32_t) EOS_RTCAudio_GetAudioInputDevicesCount(EOS_HRTCAudio Handle, const EOS_RTCAudio_GetAudioInputDevicesCountOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_GetAudioInputDevicesCount", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_GetAudioInputDevicesCount");
    eosr_trace.returns(eosr::return_count(0));
    return 0;
}

EOS_DECLARE_FUNC(const EOS_RTCAudio_AudioOutputDeviceInfo *) EOS_RTCAudio_GetAudioOutputDeviceByIndex(EOS_HRTCAudio Handle, const EOS_RTCAudio_GetAudioOutputDeviceByIndexOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_GetAudioOutputDeviceByIndex", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_GetAudioOutputDeviceByIndex");
    eosr_trace.returns(eosr::return_null_handle());
    return NULL;
}

EOS_DECLARE_FUNC(uint32_t) EOS_RTCAudio_GetAudioOutputDevicesCount(EOS_HRTCAudio Handle, const EOS_RTCAudio_GetAudioOutputDevicesCountOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_GetAudioOutputDevicesCount", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_GetAudioOutputDevicesCount");
    eosr_trace.returns(eosr::return_count(0));
    return 0;
}

EOS_DECLARE_FUNC(uint32_t) EOS_RTCAudio_GetInputDevicesCount(EOS_HRTCAudio Handle, const EOS_RTCAudio_GetInputDevicesCountOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_GetInputDevicesCount", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    uint32_t count = eos_sv_adapter::voice_bridge().is_available() ? 1u : 0u;
    SV_LOG_INFO("EOS_RTCAudio_GetInputDevicesCount -> %u", count);
    eosr_trace.returns(eosr::return_count(count));
    return count;
}

EOS_DECLARE_FUNC(uint32_t) EOS_RTCAudio_GetOutputDevicesCount(EOS_HRTCAudio Handle, const EOS_RTCAudio_GetOutputDevicesCountOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_GetOutputDevicesCount", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    uint32_t count = eos_sv_adapter::voice_bridge().is_available() ? 1u : 0u;
    SV_LOG_INFO("EOS_RTCAudio_GetOutputDevicesCount -> %u", count);
    eosr_trace.returns(eosr::return_count(count));
    return count;
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_QueryInputDevicesInformation(EOS_HRTCAudio Handle, const EOS_RTCAudio_QueryInputDevicesInformationOptions* Options, void* ClientData, const EOS_RTCAudio_OnQueryInputDevicesInformationCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_QueryInputDevicesInformation", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_QueryInputDevicesInformation");
    eos_sv_adapter::voice_bridge().is_available();
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_OnQueryInputDevicesInformationCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_QueryOutputDevicesInformation(EOS_HRTCAudio Handle, const EOS_RTCAudio_QueryOutputDevicesInformationOptions* Options, void* ClientData, const EOS_RTCAudio_OnQueryOutputDevicesInformationCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_QueryOutputDevicesInformation", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_QueryOutputDevicesInformation");
    eos_sv_adapter::voice_bridge().is_available();
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_OnQueryOutputDevicesInformationCallbackInfo));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_RTCAudio_RegisterPlatformAudioUser(EOS_HRTCAudio Handle, const EOS_RTCAudio_RegisterPlatformAudioUserOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_RegisterPlatformAudioUser", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_RegisterPlatformAudioUser");
    if (eos_sv_adapter::voice_bridge().is_available()) {
        SV_LOG_INFO("EOS_RTCAudio_RegisterPlatformAudioUser -> reporting false success (EOS_Success)");
        return EOS_EResult::EOS_Success;
    }
    eosr_trace.returns(eosr::stub_not_implemented_return());
    return EOS_EResult::EOS_NotImplemented;
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_RegisterPlatformUser(EOS_HRTCAudio Handle, const EOS_RTCAudio_RegisterPlatformUserOptions* Options, void* ClientData, const EOS_RTCAudio_OnRegisterPlatformUserCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_RegisterPlatformUser", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_RegisterPlatformUser");
    eos_sv_adapter::voice_bridge().is_available();
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_OnRegisterPlatformUserCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_RemoveNotifyAudioBeforeRender(EOS_HRTCAudio Handle, EOS_NotificationId NotificationId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_RemoveNotifyAudioBeforeRender", 0, eosr::call_mode::sync);
    (void)Handle;
    SV_LOG_INFO("EOS_RTCAudio_RemoveNotifyAudioBeforeRender (id=%llu)", static_cast<unsigned long long>(NotificationId));
    eosr::stub_remove_notification(NotificationId);
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_RemoveNotifyAudioBeforeSend(EOS_HRTCAudio Handle, EOS_NotificationId NotificationId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_RemoveNotifyAudioBeforeSend", 0, eosr::call_mode::sync);
    (void)Handle;
    SV_LOG_INFO("EOS_RTCAudio_RemoveNotifyAudioBeforeSend (id=%llu)", static_cast<unsigned long long>(NotificationId));
    eosr::stub_remove_notification(NotificationId);
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_RemoveNotifyAudioDevicesChanged(EOS_HRTCAudio Handle, EOS_NotificationId NotificationId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_RemoveNotifyAudioDevicesChanged", 0, eosr::call_mode::sync);
    (void)Handle;
    SV_LOG_INFO("EOS_RTCAudio_RemoveNotifyAudioDevicesChanged (id=%llu)", static_cast<unsigned long long>(NotificationId));
    eosr::stub_remove_notification(NotificationId);
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_RemoveNotifyAudioInputState(EOS_HRTCAudio Handle, EOS_NotificationId NotificationId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_RemoveNotifyAudioInputState", 0, eosr::call_mode::sync);
    (void)Handle;
    SV_LOG_INFO("EOS_RTCAudio_RemoveNotifyAudioInputState (id=%llu)", static_cast<unsigned long long>(NotificationId));
    eosr::stub_remove_notification(NotificationId);
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_RemoveNotifyAudioOutputState(EOS_HRTCAudio Handle, EOS_NotificationId NotificationId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_RemoveNotifyAudioOutputState", 0, eosr::call_mode::sync);
    (void)Handle;
    SV_LOG_INFO("EOS_RTCAudio_RemoveNotifyAudioOutputState (id=%llu)", static_cast<unsigned long long>(NotificationId));
    eosr::stub_remove_notification(NotificationId);
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_RemoveNotifyParticipantUpdated(EOS_HRTCAudio Handle, EOS_NotificationId NotificationId) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_RemoveNotifyParticipantUpdated", 0, eosr::call_mode::sync);
    (void)Handle;
    SV_LOG_INFO("EOS_RTCAudio_RemoveNotifyParticipantUpdated (id=%llu)", static_cast<unsigned long long>(NotificationId));
    eosr::stub_remove_notification(NotificationId);
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_RTCAudio_SendAudio(EOS_HRTCAudio Handle, const EOS_RTCAudio_SendAudioOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_SendAudio", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_SendAudio");
    if (eos_sv_adapter::voice_bridge().is_available()) {
        eos_sv_adapter::voice_bridge().poll_and_log_voice();
        SV_LOG_INFO("EOS_RTCAudio_SendAudio -> reporting false success (EOS_Success)");
        return EOS_EResult::EOS_Success;
    }
    eosr_trace.returns(eosr::stub_not_implemented_return());
    return EOS_EResult::EOS_NotImplemented;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_RTCAudio_SetAudioInputSettings(EOS_HRTCAudio Handle, const EOS_RTCAudio_SetAudioInputSettingsOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_SetAudioInputSettings", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_SetAudioInputSettings");
    if (eos_sv_adapter::voice_bridge().is_available()) {
        SV_LOG_INFO("EOS_RTCAudio_SetAudioInputSettings -> reporting false success (EOS_Success)");
        return EOS_EResult::EOS_Success;
    }
    eosr_trace.returns(eosr::stub_not_implemented_return());
    return EOS_EResult::EOS_NotImplemented;
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_RTCAudio_SetAudioOutputSettings(EOS_HRTCAudio Handle, const EOS_RTCAudio_SetAudioOutputSettingsOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_SetAudioOutputSettings", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_SetAudioOutputSettings");
    if (eos_sv_adapter::voice_bridge().is_available()) {
        SV_LOG_INFO("EOS_RTCAudio_SetAudioOutputSettings -> reporting false success (EOS_Success)");
        return EOS_EResult::EOS_Success;
    }
    eosr_trace.returns(eosr::stub_not_implemented_return());
    return EOS_EResult::EOS_NotImplemented;
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_SetInputDeviceSettings(EOS_HRTCAudio Handle, const EOS_RTCAudio_SetInputDeviceSettingsOptions* Options, void* ClientData, const EOS_RTCAudio_OnSetInputDeviceSettingsCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_SetInputDeviceSettings", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_SetInputDeviceSettings");
    eos_sv_adapter::voice_bridge().is_available();
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_OnSetInputDeviceSettingsCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_SetOutputDeviceSettings(EOS_HRTCAudio Handle, const EOS_RTCAudio_SetOutputDeviceSettingsOptions* Options, void* ClientData, const EOS_RTCAudio_OnSetOutputDeviceSettingsCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_SetOutputDeviceSettings", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_SetOutputDeviceSettings");
    eos_sv_adapter::voice_bridge().is_available();
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_OnSetOutputDeviceSettingsCallbackInfo));
}

EOS_DECLARE_FUNC(EOS_EResult) EOS_RTCAudio_UnregisterPlatformAudioUser(EOS_HRTCAudio Handle, const EOS_RTCAudio_UnregisterPlatformAudioUserOptions* Options) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_UnregisterPlatformAudioUser", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::sync);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_UnregisterPlatformAudioUser");
    if (eos_sv_adapter::voice_bridge().is_available()) {
        SV_LOG_INFO("EOS_RTCAudio_UnregisterPlatformAudioUser -> reporting false success (EOS_Success)");
        return EOS_EResult::EOS_Success;
    }
    eosr_trace.returns(eosr::stub_not_implemented_return());
    return EOS_EResult::EOS_NotImplemented;
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_UnregisterPlatformUser(EOS_HRTCAudio Handle, const EOS_RTCAudio_UnregisterPlatformUserOptions* Options, void* ClientData, const EOS_RTCAudio_OnUnregisterPlatformUserCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_UnregisterPlatformUser", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_UnregisterPlatformUser");
    eos_sv_adapter::voice_bridge().is_available();
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_OnUnregisterPlatformUserCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_UpdateParticipantVolume(EOS_HRTCAudio Handle, const EOS_RTCAudio_UpdateParticipantVolumeOptions* Options, void* ClientData, const EOS_RTCAudio_OnUpdateParticipantVolumeCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_UpdateParticipantVolume", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_UpdateParticipantVolume");
    eos_sv_adapter::voice_bridge().is_available();
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_UpdateParticipantVolumeCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_UpdateReceiving(EOS_HRTCAudio Handle, const EOS_RTCAudio_UpdateReceivingOptions* Options, void* ClientData, const EOS_RTCAudio_OnUpdateReceivingCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_UpdateReceiving", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_UpdateReceiving");
    eos_sv_adapter::voice_bridge().is_available();
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_UpdateReceivingCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_UpdateReceivingVolume(EOS_HRTCAudio Handle, const EOS_RTCAudio_UpdateReceivingVolumeOptions* Options, void* ClientData, const EOS_RTCAudio_OnUpdateReceivingVolumeCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_UpdateReceivingVolume", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_UpdateReceivingVolume");
    eos_sv_adapter::voice_bridge().is_available();
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_UpdateReceivingVolumeCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_UpdateSending(EOS_HRTCAudio Handle, const EOS_RTCAudio_UpdateSendingOptions* Options, void* ClientData, const EOS_RTCAudio_OnUpdateSendingCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_UpdateSending", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    (void)Options;
    bool sending = (Options && Options->AudioStatus == EOS_ERTCAudioStatus::EOS_RTCAS_Enabled);
    SV_LOG_INFO("EOS_RTCAudio_UpdateSending (sending=%s)", sending ? "true" : "false");
    if (eos_sv_adapter::voice_bridge().is_available()) {
        eos_sv_adapter::voice_bridge().set_sending(sending);
    }
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_UpdateSendingCallbackInfo));
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_UpdateSendingVolume(EOS_HRTCAudio Handle, const EOS_RTCAudio_UpdateSendingVolumeOptions* Options, void* ClientData, const EOS_RTCAudio_OnUpdateSendingVolumeCallback CompletionDelegate) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_UpdateSendingVolume", (Options != NULL) ? Options->ApiVersion : 0, eosr::call_mode::async);
    (void)Handle;
    (void)Options;
    SV_LOG_INFO("EOS_RTCAudio_UpdateSendingVolume");
    eos_sv_adapter::voice_bridge().is_available();
    eosr::stub_complete(ClientData,
        reinterpret_cast<eosr::completion_delegate>(CompletionDelegate), sizeof(EOS_RTCAudio_UpdateSendingVolumeCallbackInfo));
}

// --- eos_rtc_audio_types.h ---

EOS_DECLARE_FUNC(void) EOS_RTCAudio_InputDeviceInformation_Release(EOS_RTCAudio_InputDeviceInformation* DeviceInformation) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_InputDeviceInformation_Release", 0, eosr::call_mode::sync);
    (void)DeviceInformation;
    SV_LOG_INFO("EOS_RTCAudio_InputDeviceInformation_Release");
}

EOS_DECLARE_FUNC(void) EOS_RTCAudio_OutputDeviceInformation_Release(EOS_RTCAudio_OutputDeviceInformation* DeviceInformation) {
    eosr::trace_scope eosr_trace(eosr::global_tracer(), "EOS_RTCAudio_OutputDeviceInformation_Release", 0, eosr::call_mode::sync);
    (void)DeviceInformation;
    SV_LOG_INFO("EOS_RTCAudio_OutputDeviceInformation_Release");
}