#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmsystem.h>
#include <propsys.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "ole32.lib")

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

constexpr uint32_t kPcmEventType = 1002;
constexpr uint32_t kPcmFrameBytes = 640;
constexpr int kRecordRetryAttempts = 240;
constexpr int kRecordRetryDelayMs = 500;
constexpr int kMaxPendingAudioBuffers = 8;

struct DmConfig {
    const char* supported_models;
    uint32_t option_a;
    uint32_t option_b;
    uint32_t option_c;
    uint32_t option_d;
    uint8_t option_e;
    uint8_t padding[7];
};

static_assert(sizeof(DmConfig) == 32);

constexpr const char kSupportedModels[] =
    "M110|M520|M610|M610PRO|M111|G50|AM30|M320|M211|FeiShu_S|M211X|"
    "M610 Spark|M210X|AM50|M110T|M320 Spark|AM50 Ultra 1|AM50 Ultra 2|"
    "AM50 Ultra 3|M520 Spark|M610Pro|M211 Spark|AM10|M111 Spark|AM60|"
    "AM50 Pro 1|AM50 Pro 2|AM50 Pro 3|AM50 Ultra+ 1|AM50 Ultra+ 2|"
    "AM50 Ultra+ 3|AM40 1|AM40 2|AM40 3|M110 Pro|LM20|T8|D1|D1 Pro|"
    "D1Lite|K1|N18|T8Lite|H300|iFLYMouse|iFLYMouse Pro|iFLYMouse Lite|"
    "M210|S1|S2|iFLY KD101|Dongle Mic|AI-Hub|K310|K710|Lite|"
    "iFLYMouse AI|AM50 Ultra|M610 Ultra|AM50 Pro|AM50 Ultra+|AM40";

using DmHandle = void*;
using DmCreateFn = int(__cdecl*)(const DmConfig*, void*, void*, DmHandle*);
using DmSimpleFn = int(__cdecl*)(DmHandle);
using DmRecordFn = int(__cdecl*)(DmHandle, const char*, size_t);
using DmAbiVersionFn = uint32_t(__cdecl*)();
using AppendDataFn = int(__cdecl*)(DmHandle, const uint8_t*, uint32_t);

struct AudioPacket {
    WAVEHDR header{};
    std::vector<uint8_t> bytes;
    AudioPacket* next = nullptr;
};

struct RuntimeOptions {
    int seconds = 0;
    std::wstring sdkDir = L"native";
    std::wstring playbackDevice = L"CABLE Input";
    std::string deviceAddress;
    std::string usbAddress;
    bool injectHotkey = true;
    bool toggleButton = false;
    bool probeStoppedKey = false;
    bool hardwareToggle = false;
    bool tapHotkey = false;
    bool listAudioDevices = false;
};

static std::atomic<bool> g_key_down{false};
static std::atomic<bool> g_button_down{false};
static bool g_toggle_button = false;
static bool g_probe_stopped_key = false;
static bool g_hardware_toggle = false;
static bool g_tap_hotkey = false;
static std::atomic<bool> g_requested_recording{false};
static std::atomic<bool> g_hotkey_down{false};
static std::atomic<bool> g_inject_hotkey{true};
static std::atomic<bool> g_running{true};
static std::atomic<int> g_pending_audio_buffers{0};
static std::atomic<AudioPacket*> g_completed_audio{nullptr};
static HWAVEOUT g_wave_out = nullptr;
static AppendDataFn g_original_append_data = nullptr;
static std::mutex g_log_mutex;
static std::ofstream g_log_file;

std::string WideToUtf8(const std::wstring& value) {
    if (value.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr
    );
    if (size <= 0) {
        return "<encoding failed>";
    }
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), size, nullptr, nullptr
    );
    return result;
}

void Log(const std::string& message) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    std::cout << message << '\n';
    std::cout.flush();
    if (g_log_file.is_open()) {
        g_log_file << message << '\n';
        g_log_file.flush();
    }
}

std::string ExtractM111Address(const std::string& line) {
    constexpr const char kMarker[] = "Found device: M111 (BluetoothLE#";
    const size_t marker_position = line.find(kMarker);
    if (marker_position == std::string::npos) {
        return {};
    }

    const size_t id_start = marker_position + sizeof(kMarker) - 1;
    const size_t id_end = line.find(')', id_start);
    if (id_end == std::string::npos) {
        return {};
    }

    const std::string id = line.substr(id_start, id_end - id_start);
    const size_t separator = id.rfind('-');
    if (separator == std::string::npos) {
        return {};
    }

    std::string address = id.substr(separator + 1);
    if (address.size() != 17) {
        return {};
    }
    for (size_t index = 0; index < address.size(); ++index) {
        const bool separator_position = index % 3 == 2;
        if (separator_position) {
            if (address[index] != ':') {
                return {};
            }
        } else if (!std::isxdigit(static_cast<unsigned char>(address[index]))) {
            return {};
        }
    }

    std::transform(address.begin(), address.end(), address.begin(), [](unsigned char value) {
        return static_cast<char>(std::toupper(value));
    });
    return address;
}

std::string DiscoverM111Address(
    const fs::path& sdk_log_path,
    std::chrono::milliseconds timeout,
    std::streamoff start_offset
) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        std::ifstream input(sdk_log_path);
        input.seekg(start_offset);
        std::string line;
        std::string latest_address;
        while (std::getline(input, line)) {
            const std::string address = ExtractM111Address(line);
            if (!address.empty()) {
                latest_address = address;
            }
        }
        if (!latest_address.empty()) {
            return latest_address;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
    return {};
}

std::string ExtractUsbAddress(const std::string& line) {
    constexpr const char kMarker[] = "usb found addr=";
    const size_t marker_position = line.find(kMarker);
    if (marker_position == std::string::npos) {
        return {};
    }

    const size_t value_start = marker_position + sizeof(kMarker) - 1;
    size_t value_end = value_start;
    while (value_end < line.size() &&
           std::isdigit(static_cast<unsigned char>(line[value_end]))) {
        ++value_end;
    }
    return value_end > value_start ? line.substr(value_start, value_end - value_start) : "";
}

std::string DiscoverUsbAddress(
    const fs::path& sdk_log_path,
    std::streamoff start_offset
) {
    std::ifstream input(sdk_log_path);
    input.seekg(start_offset);
    std::string line;
    std::string latest_address;
    while (std::getline(input, line)) {
        const std::string address = ExtractUsbAddress(line);
        if (!address.empty()) {
            latest_address = address;
        }
    }
    return latest_address;
}

std::wstring NormalizeHardwareId(const std::wstring& path) {
    std::wstring normalized = path;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(), towlower);
    return normalized;
}

bool ContainsInsensitive(const std::wstring& text, const std::wstring& needle) {
    return NormalizeHardwareId(text).find(NormalizeHardwareId(needle)) != std::wstring::npos;
}

void InjectRightAlt(bool down) {
    if (!g_inject_hotkey.load()) {
        return;
    }
    if (down) {
        if (g_hotkey_down.exchange(true)) {
            return;
        }
    } else if (!g_hotkey_down.exchange(false)) {
        return;
    }

    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = VK_RMENU;
    input.ki.dwFlags = KEYEVENTF_EXTENDEDKEY | (down ? 0 : KEYEVENTF_KEYUP);
    if (SendInput(1, &input, sizeof(input)) != 1) {
        g_hotkey_down.store(!down);
        Log("hotkey_error SendInput failed code=" + std::to_string(GetLastError()));
    } else {
        Log(down ? "hotkey_down VK_RMENU" : "hotkey_up VK_RMENU");
    }
}

void SetRecordingGate(bool down) {
    const bool previous = g_key_down.exchange(down);
    if (previous == down) {
        return;
    }

    if (down) {
        Log("button_down");
        if (g_tap_hotkey) {
            INPUT keys[2]{};
            keys[0].type = keys[1].type = INPUT_KEYBOARD;
            keys[0].ki.wVk = keys[1].ki.wVk = VK_RMENU;
            keys[0].ki.dwFlags = KEYEVENTF_EXTENDEDKEY;
            keys[1].ki.dwFlags = KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP;
            const UINT sent = SendInput(2, keys, sizeof(INPUT));
            Log("hotkey_tap_start sent=" + std::to_string(sent));
        } else {
            InjectRightAlt(true);
        }
        if (g_wave_out != nullptr) {
            Log("audio_gate_open");
        }
    } else {
        Log("button_up");
        if (g_tap_hotkey) {
            INPUT keys[2]{};
            keys[0].type = keys[1].type = INPUT_KEYBOARD;
            keys[0].ki.wVk = keys[1].ki.wVk = VK_RMENU;
            keys[0].ki.dwFlags = KEYEVENTF_EXTENDEDKEY;
            keys[1].ki.dwFlags = KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP;
            const UINT sent = SendInput(2, keys, sizeof(INPUT));
            Log("hotkey_tap_stop sent=" + std::to_string(sent));
        } else {
            InjectRightAlt(false);
        }
        if (g_wave_out != nullptr) {
            waveOutReset(g_wave_out);
        }
    }
}

void HandleButtonState(bool down) {
    if (g_button_down.exchange(down) == down) {
        return;
    }
    if (g_probe_stopped_key) {
        Log(down ? "stopped_probe_button_down" : "stopped_probe_button_up");
        return;
    }
    if (g_hardware_toggle) {
        if (down) {
            const bool desired = !g_requested_recording.load();
            g_requested_recording.store(desired);
            Log(desired ? "hardware_start_requested" : "hardware_stop_requested");
        }
        return;
    }
    if (g_toggle_button) {
        if (down) {
            SetRecordingGate(!g_key_down.load());
        }
    } else {
        SetRecordingGate(down);
    }
}

void CALLBACK WaveOutCallback(
    HWAVEOUT,
    UINT message,
    DWORD_PTR,
    DWORD_PTR parameter1,
    DWORD_PTR
) {
    if (message != WOM_DONE || parameter1 == 0) {
        return;
    }
    auto* packet = reinterpret_cast<AudioPacket*>(parameter1);
    AudioPacket* head = g_completed_audio.load(std::memory_order_relaxed);
    do {
        packet->next = head;
    } while (!g_completed_audio.compare_exchange_weak(
        head, packet, std::memory_order_release, std::memory_order_relaxed));
}

void ReclaimCompletedAudio() {
    AudioPacket* packet = g_completed_audio.exchange(nullptr, std::memory_order_acquire);
    while (packet != nullptr) {
        AudioPacket* next = packet->next;
        waveOutUnprepareHeader(g_wave_out, &packet->header, sizeof(packet->header));
        delete packet;
        g_pending_audio_buffers.fetch_sub(1);
        packet = next;
    }
}

bool FindPlaybackDevice(const std::wstring& substring, UINT& device_index, std::wstring& name) {
    const UINT count = waveOutGetNumDevs();
    for (UINT index = 0; index < count; ++index) {
        WAVEOUTCAPSW caps{};
        if (waveOutGetDevCapsW(index, &caps, sizeof(caps)) != MMSYSERR_NOERROR) {
            continue;
        }
        name = caps.szPname;
        if (ContainsInsensitive(name, substring)) {
            device_index = index;
            return true;
        }
    }
    return false;
}

bool OpenPlaybackDevice(const std::wstring& substring) {
    UINT device_index = 0;
    std::wstring name;
    if (!FindPlaybackDevice(substring, device_index, name)) {
        Log("audio_device_not_found substring=" + WideToUtf8(substring));
        return false;
    }

    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 1;
    format.nSamplesPerSec = 16000;
    format.wBitsPerSample = 16;
    format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
    format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;

    const MMRESULT result = waveOutOpen(
        &g_wave_out,
        device_index,
        &format,
        reinterpret_cast<DWORD_PTR>(WaveOutCallback),
        0,
        CALLBACK_FUNCTION
    );
    if (result != MMSYSERR_NOERROR) {
        Log("audio_device_open_failed code=" + std::to_string(result));
        g_wave_out = nullptr;
        return false;
    }

    std::wcout << L"audio_device=\"" << name << L"\" index=" << device_index << L'\n';
    std::wcout.flush();
    return true;
}

void ListAudioDevices() {
    const UINT playback_count = waveOutGetNumDevs();
    std::cout << "Playback devices (" << playback_count << "):\n";
    for (UINT index = 0; index < playback_count; ++index) {
        WAVEOUTCAPSW caps{};
        if (waveOutGetDevCapsW(index, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            std::cout << "  " << index << ": " << WideToUtf8(caps.szPname) << '\n';
        }
    }

    const UINT recording_count = waveInGetNumDevs();
    std::cout << "Recording devices (" << recording_count << "):\n";
    for (UINT index = 0; index < recording_count; ++index) {
        WAVEINCAPSW caps{};
        if (waveInGetDevCapsW(index, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            std::cout << "  " << index << ": " << WideToUtf8(caps.szPname) << '\n';
        }
    }

    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(com_result)) {
        std::cout << "Default endpoints: unavailable (COM error)\n";
        std::cout.flush();
        return;
    }

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT result = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_INPROC_SERVER,
        __uuidof(IMMDeviceEnumerator),
        reinterpret_cast<void**>(&enumerator)
    );
    if (SUCCEEDED(result) && enumerator != nullptr) {
        const std::pair<EDataFlow, const char*> endpoints[] = {
            {eRender, "Default playback"},
            {eCapture, "Default recording"}
        };
        for (const auto& [flow, label] : endpoints) {
            IMMDevice* device = nullptr;
            result = enumerator->GetDefaultAudioEndpoint(flow, eConsole, &device);
            if (FAILED(result) || device == nullptr) {
                std::cout << label << ": unavailable\n";
                continue;
            }

            IPropertyStore* properties = nullptr;
            result = device->OpenPropertyStore(STGM_READ, &properties);
            if (SUCCEEDED(result) && properties != nullptr) {
                PROPVARIANT value;
                PropVariantInit(&value);
                result = properties->GetValue(PKEY_Device_FriendlyName, &value);
                if (SUCCEEDED(result) && value.vt == VT_LPWSTR && value.pwszVal != nullptr) {
                    std::cout << label << ": " << WideToUtf8(value.pwszVal) << '\n';
                } else {
                    std::cout << label << ": unavailable\n";
                }
                PropVariantClear(&value);
                properties->Release();
            } else {
                std::cout << label << ": unavailable\n";
            }

            LPWSTR device_id = nullptr;
            if (SUCCEEDED(device->GetId(&device_id)) && device_id != nullptr) {
                std::cout << "  ID: " << WideToUtf8(device_id) << '\n';
                CoTaskMemFree(device_id);
            }
            device->Release();
        }
        enumerator->Release();
    } else {
        std::cout << "Default endpoints: unavailable (device enumerator error)\n";
    }

    if (SUCCEEDED(com_result)) {
        CoUninitialize();
    }
    std::cout.flush();
}

void QueuePcm(const uint8_t* data, uint32_t length) {
    if (!g_key_down.load() || g_wave_out == nullptr || data == nullptr || length == 0) {
        return;
    }
    if (g_pending_audio_buffers.load() >= kMaxPendingAudioBuffers) {
        return;
    }

    auto* packet = new AudioPacket();
    packet->bytes.assign(data, data + length);
    packet->header.lpData = reinterpret_cast<LPSTR>(packet->bytes.data());
    packet->header.dwBufferLength = length;

    MMRESULT result = waveOutPrepareHeader(g_wave_out, &packet->header, sizeof(packet->header));
    if (result != MMSYSERR_NOERROR) {
        delete packet;
        return;
    }

    g_pending_audio_buffers.fetch_add(1);
    result = waveOutWrite(g_wave_out, &packet->header, sizeof(packet->header));
    if (result != MMSYSERR_NOERROR) {
        g_pending_audio_buffers.fetch_sub(1);
        waveOutUnprepareHeader(g_wave_out, &packet->header, sizeof(packet->header));
        delete packet;
    }
}

static int64_t __cdecl EventCallback(
    uint32_t event_type,
    const uint8_t* data,
    size_t length,
    void*,
    uintptr_t value,
    void*,
    uintptr_t,
    void*
) {
    if (event_type == kPcmEventType) {
        QueuePcm(data, static_cast<uint32_t>(length));
    } else {
        Log(
            "manager_event type=" + std::to_string(event_type) +
            " value=" + std::to_string(value) +
            " length=" + std::to_string(length)
        );
    }
    return 1;
}

uint32_t ReadUint32Le(const uint8_t* data) {
    return static_cast<uint32_t>(data[0]) |
        (static_cast<uint32_t>(data[1]) << 8) |
        (static_cast<uint32_t>(data[2]) << 16) |
        (static_cast<uint32_t>(data[3]) << 24);
}

bool IsKeyStateFrame(const uint8_t* data, uint32_t length, bool& down) {
    if (data == nullptr || length < 12 || data[0] != 0xfe || data[2] != 0x09) {
        return false;
    }
    if (ReadUint32Le(data + 3) != 5 || data[7] != 1 || data[8] > 1) {
        return false;
    }
    down = data[8] != 0;
    return true;
}

int __cdecl AppendDataDetour(DmHandle handle, const uint8_t* data, uint32_t length) {
    bool down = false;
    if (IsKeyStateFrame(data, length, down)) {
        HandleButtonState(down);
    }
    return g_original_append_data(handle, data, length);
}

bool WriteAbsoluteJump(void* source, const void* destination) {
    uint8_t jump[12] = {0x48, 0xb8};
    const auto address = reinterpret_cast<uintptr_t>(destination);
    std::memcpy(jump + 2, &address, sizeof(address));
    jump[10] = 0xff;
    jump[11] = 0xe0;
    std::memcpy(source, jump, sizeof(jump));
    return true;
}

bool InstallAppendDataHook(HMODULE module) {
    auto* target = reinterpret_cast<uint8_t*>(
        GetProcAddress(module, "mspeech_framework_append_data")
    );
    if (target == nullptr) {
        Log("hook_error append_data export missing");
        return false;
    }

    const uint8_t expectedPrologue[13] = {
        0x55, 0x41, 0x56, 0x56, 0x57, 0x53,
        0x48, 0x81, 0xec, 0x80, 0x00, 0x00, 0x00
    };
    if (std::memcmp(target, expectedPrologue, sizeof(expectedPrologue)) != 0) {
        Log("hook_error unexpected append_data prologue");
        return false;
    }

    auto* trampoline = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)
    );
    if (trampoline == nullptr) {
        Log("hook_error VirtualAlloc failed code=" + std::to_string(GetLastError()));
        return false;
    }

    std::memcpy(trampoline, target, sizeof(expectedPrologue));
    WriteAbsoluteJump(trampoline + sizeof(expectedPrologue), target + sizeof(expectedPrologue));
    g_original_append_data = reinterpret_cast<AppendDataFn>(trampoline);

    DWORD old_protection = 0;
    if (!VirtualProtect(target, sizeof(expectedPrologue), PAGE_EXECUTE_READWRITE, &old_protection)) {
        Log("hook_error VirtualProtect failed code=" + std::to_string(GetLastError()));
        return false;
    }

    std::memset(target, 0x90, sizeof(expectedPrologue));
    WriteAbsoluteJump(target, reinterpret_cast<void*>(&AppendDataDetour));
    VirtualProtect(target, sizeof(expectedPrologue), old_protection, &old_protection);
    FlushInstructionCache(GetCurrentProcess(), target, sizeof(expectedPrologue));
    Log("hook_installed append_data=" + std::to_string(reinterpret_cast<uintptr_t>(target)));
    return true;
}

RuntimeOptions ParseOptions(int argc, wchar_t** argv) {
    RuntimeOptions options;
    for (int index = 1; index < argc; ++index) {
        const std::wstring argument = argv[index];
        if (argument == L"--seconds" && index + 1 < argc) {
            options.seconds = static_cast<int>(
                std::max(0L, std::wcstol(argv[++index], nullptr, 10))
            );
        } else if (argument == L"--sdk-dir" && index + 1 < argc) {
            options.sdkDir = argv[++index];
        } else if (argument == L"--device" && index + 1 < argc) {
            options.playbackDevice = argv[++index];
        } else if (argument == L"--device-address" && index + 1 < argc) {
            options.deviceAddress = WideToUtf8(argv[++index]);
        } else if (argument == L"--usb-address" && index + 1 < argc) {
            options.usbAddress = WideToUtf8(argv[++index]);
        } else if (argument == L"--no-hotkey") {
            options.injectHotkey = false;
        } else if (argument == L"--toggle-button") {
            options.toggleButton = true;
        } else if (argument == L"--probe-stopped-key") {
            options.probeStoppedKey = true;
        } else if (argument == L"--hardware-toggle") {
            options.hardwareToggle = true;
        } else if (argument == L"--tap-hotkey") {
            options.tapHotkey = true;
        } else if (argument == L"--list-audio-devices") {
            options.listAudioDevices = true;
        } else if (argument == L"--help") {
            std::wcout
                << L"Usage: m111_bridge [--seconds N] [--sdk-dir PATH] "
                   L"[--device TEXT] [--device-address ADDRESS] "
                   L"[--usb-address NUMBER] [--no-hotkey] [--toggle-button] [--list-audio-devices]\n";
            std::exit(0);
        }
    }
    return options;
}

int wmain(int argc, wchar_t** argv) {
    const RuntimeOptions options = ParseOptions(argc, argv);
    g_inject_hotkey.store(options.injectHotkey);
    g_toggle_button = options.toggleButton;
    g_probe_stopped_key = options.probeStoppedKey;
    g_hardware_toggle = options.hardwareToggle;
    g_tap_hotkey = options.tapHotkey && options.injectHotkey;
    if (options.listAudioDevices) {
        ListAudioDevices();
        return 0;
    }
    SetEnvironmentVariableW(L"MSPEECH_SDK_DIR", options.sdkDir.c_str());
    SetEnvironmentVariableW(L"MSPEECH_CHANNEL", L"mspeech");

    std::vector<wchar_t> executable_path(MAX_PATH);
    DWORD executable_path_length = 0;
    while (true) {
        executable_path_length = GetModuleFileNameW(
            nullptr, executable_path.data(), static_cast<DWORD>(executable_path.size())
        );
        if (executable_path_length == 0) {
            Log("executable_path_failed code=" + std::to_string(GetLastError()));
            return 1;
        }
        if (executable_path_length < executable_path.size() - 1) {
            break;
        }
        executable_path.resize(executable_path.size() * 2);
    }

    const fs::path project_root =
        fs::path(std::wstring(executable_path.data(), executable_path_length)).parent_path().parent_path();
    const fs::path export_dir = project_root / L"exports";
    std::error_code filesystem_error;
    fs::create_directories(export_dir, filesystem_error);
    if (filesystem_error) {
        Log("export_directory_failed " + filesystem_error.message());
        return 1;
    }
    const fs::path sdk_log_path = export_dir / L"bridge_sdk.log";
    SetEnvironmentVariableW(L"MS_LOG_FILE", sdk_log_path.c_str());
    g_log_file.open(export_dir / L"bridge.log", std::ios::app);

    if (!OpenPlaybackDevice(options.playbackDevice)) {
        Log("bridge_start_failed audio_output_unavailable");
        return 1;
    }

    const fs::path dll_path = fs::path(options.sdkDir) / L"windows" / L"mspeech_device.dll";
    if (!fs::exists(dll_path)) {
        Log("dll_not_found " + dll_path.string());
        return 1;
    }

    SetDllDirectoryW(dll_path.parent_path().c_str());
    HMODULE module = LoadLibraryExW(
        dll_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH
    );
    if (module == nullptr) {
        Log("load_library_failed code=" + std::to_string(GetLastError()));
        return 2;
    }

    if (!InstallAppendDataHook(module)) {
        FreeLibrary(module);
        return 3;
    }

    auto dm_abi_version = reinterpret_cast<DmAbiVersionFn>(
        GetProcAddress(module, "mspeech_dm_abi_version")
    );
    auto dm_create = reinterpret_cast<DmCreateFn>(
        GetProcAddress(module, "mspeech_dm_create")
    );
    auto dm_start = reinterpret_cast<DmSimpleFn>(
        GetProcAddress(module, "mspeech_dm_start")
    );
    auto dm_start_record = reinterpret_cast<DmRecordFn>(
        GetProcAddress(module, "mspeech_dm_start_record")
    );
    auto dm_stop_record = reinterpret_cast<DmRecordFn>(
        GetProcAddress(module, "mspeech_dm_stop_record")
    );
    auto dm_stop = reinterpret_cast<DmSimpleFn>(
        GetProcAddress(module, "mspeech_dm_stop")
    );
    auto dm_destroy = reinterpret_cast<DmSimpleFn>(
        GetProcAddress(module, "mspeech_dm_destroy")
    );
    if (!dm_abi_version || !dm_create || !dm_start || !dm_start_record ||
        !dm_stop_record || !dm_stop || !dm_destroy) {
        Log("manager_export_missing");
        FreeLibrary(module);
        return 4;
    }

    Log("dm_abi_version=" + std::to_string(dm_abi_version()));

    DmConfig config{kSupportedModels, 0, 1, 1, 0, 1, {}};
    DmHandle manager = nullptr;
    int result = dm_create(
        &config,
        reinterpret_cast<void*>(&EventCallback),
        &config,
        &manager
    );
    Log("dm_create=" + std::to_string(result));
    if (result != 0 || manager == nullptr) {
        FreeLibrary(module);
        return 5;
    }

    std::error_code log_size_error;
    const auto sdk_log_size = fs::file_size(sdk_log_path, log_size_error);
    const std::streamoff sdk_log_start = log_size_error
        ? 0
        : static_cast<std::streamoff>(sdk_log_size);

    result = dm_start(manager);
    Log("dm_start=" + std::to_string(result));
    if (result != 0) {
        dm_destroy(manager);
        FreeLibrary(module);
        return 6;
    }

    std::vector<std::string> record_addresses;
    if (!options.deviceAddress.empty()) {
        record_addresses.push_back(options.deviceAddress);
    }
    if (!options.usbAddress.empty()) {
        record_addresses.push_back(options.usbAddress);
    }

    if (options.deviceAddress.empty() && record_addresses.empty()) {
        Log("waiting_for_device_address");
        const std::string ble_address = DiscoverM111Address(
            sdk_log_path,
            std::chrono::seconds(45),
            sdk_log_start
        );
        if (!ble_address.empty()) {
            record_addresses.push_back(ble_address);
        }
    }

    if (record_addresses.empty()) {
        Log("device_address_not_found");
        dm_stop(manager);
        dm_destroy(manager);
        FreeLibrary(module);
        return 7;
    }
    for (const std::string& address : record_addresses) {
        Log("record_key=" + address);
    }

    result = -1;
    std::string record_address;
    for (int attempt = 1; attempt <= kRecordRetryAttempts; ++attempt) {
        const std::string& candidate =
            record_addresses[static_cast<size_t>(attempt - 1) % record_addresses.size()];
        result = dm_start_record(
            manager,
            candidate.c_str(),
            candidate.size() + 1
        );
        Log(
            "dm_start_record attempt=" + std::to_string(attempt) +
            " key=" + candidate +
            " result=" + std::to_string(result)
        );
        if (result >= 0) {
            record_address = candidate;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kRecordRetryDelayMs));
    }
    if (result < 0) {
        dm_stop(manager);
        dm_destroy(manager);
        FreeLibrary(module);
        return 8;
    }

    if (options.probeStoppedKey || options.hardwareToggle) {
        const int stop_result = dm_stop_record(
            manager, record_address.c_str(), record_address.size() + 1
        );
        Log("stopped_probe_stop_result=" + std::to_string(stop_result));
        if (stop_result < 0) {
            dm_stop(manager);
            dm_destroy(manager);
            FreeLibrary(module);
            return 9;
        }
        Log(options.hardwareToggle ? "hardware_toggle_ready" : "stopped_probe_ready");
    } else {
        Log("bridge_ready");
    }
    const auto deadline = options.seconds > 0
        ? std::chrono::steady_clock::now() + std::chrono::seconds(options.seconds)
        : std::chrono::steady_clock::time_point::max();
    bool hardware_recording = !options.hardwareToggle;
    while (g_running.load() && std::chrono::steady_clock::now() < deadline) {
        if (options.hardwareToggle && g_requested_recording.load() != hardware_recording) {
            const bool start = g_requested_recording.load();
            if (!start) SetRecordingGate(false);
            const int change_result = start
                ? dm_start_record(manager, record_address.c_str(), record_address.size() + 1)
                : dm_stop_record(manager, record_address.c_str(), record_address.size() + 1);
            Log(std::string(start ? "hardware_start_result=" : "hardware_stop_result=") + std::to_string(change_result));
            if (change_result >= 0) {
                hardware_recording = start;
                if (start) SetRecordingGate(true);
            } else {
                g_requested_recording.store(hardware_recording);
            }
        }
        ReclaimCompletedAudio();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    if (g_key_down.load()) {
        SetRecordingGate(false);
    }
    InjectRightAlt(false);

    if (!options.probeStoppedKey && hardware_recording) {
        dm_stop_record(manager, record_address.c_str(), record_address.size() + 1);
    }
    dm_stop(manager);
    dm_destroy(manager);
    if (g_wave_out != nullptr) {
        waveOutReset(g_wave_out);
        ReclaimCompletedAudio();
        waveOutClose(g_wave_out);
        g_wave_out = nullptr;
    }
    FreeLibrary(module);
    Log("bridge_stopped");
    return 0;
}

