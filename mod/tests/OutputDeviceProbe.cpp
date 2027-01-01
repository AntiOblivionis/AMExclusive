#include "OutputDevices.h"
#include "audio_v2/AudioCoreCoordinator.h"
#include <audiopolicy.h>
#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <io.h>

using namespace ammod::audio_v2;
using Microsoft::WRL::ComPtr;

static bool Idle(IMMDeviceEnumerator* enumerator, const std::wstring& id) {
    ComPtr<IMMDevice> device;
    ComPtr<IAudioSessionManager2> manager;
    ComPtr<IAudioSessionEnumerator> sessions;
    int count{};
    if (FAILED(enumerator->GetDevice(id.c_str(), &device)) ||
        FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(manager.GetAddressOf()))) ||
        FAILED(manager->GetSessionEnumerator(&sessions)) ||
        FAILED(sessions->GetCount(&count))) return false;
    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> session;
        AudioSessionState state{};
        if (FAILED(sessions->GetSession(i, &session)) || FAILED(session->GetState(&state)) ||
            state == AudioSessionStateActive) return false;
    }
    return true;
}

#define CHECK(expr) do { if (!(expr)) { wprintf(L"FAIL line %d hr=%08lx\n", __LINE__, hr); return 1; } } while (0)

int wmain(int argc, wchar_t** argv) {
    _setmode(_fileno(stdout), _O_U8TEXT);
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    CHECK(SUCCEEDED(hr));
    ammod::audio::OutputDevices devices;
    const auto outputs = ammod::audio::EnumerateOutputs(devices.Enumerator());
    CHECK(outputs);
    const auto current = devices.DefaultId();
    for (const auto& output : *outputs) {
        wprintf(L"%ls %ls %ls\n", output.id == current ? L"default" :
            Idle(devices.Enumerator(), output.id) ? L"idle" : L"busy", output.name.c_str(), output.id.c_str());
    }
    if (argc == 1) return 0;
    CHECK(argc == 4 && !wcscmp(argv[1], L"--switch"));
    const std::wstring first(argv[2]), second(argv[3]);
    CHECK(first != second && !first.empty() && !second.empty() && first != current && second != current);
    for (const auto& id : {first, second}) {
        CHECK(std::any_of(outputs->begin(), outputs->end(), [&](const auto& device) { return id == device.id; }));
        CHECK(Idle(devices.Enumerator(), id));
    }
    AudioCoreCoordinator core;
    AudioCoreCoordinatorConfig config{};
    config.sink.format = {48000, 2, 16, 16};
    config.sink.periodFrames = 960;
    config.sink.allowResampling = true;
    config.queueCapacity = 64;
    config.mediaGeneration = 17;
    CHECK(SUCCEEDED(hr = core.Enable(config)));
    CHECK(core.SwitchEndpoint(first) == S_FALSE && core.EndpointId() == first);
    float silence[kMaxBlockSamples]{};
    for (unsigned i = 0; i < 48; ++i)
        CHECK(core.PushP0Interleaved(i * kMaxBlockFrames, silence, kMaxBlockFrames, false, false));
    CHECK(SUCCEEDED(hr = core.OpenEndpoint()));
    CHECK(SUCCEEDED(hr = core.Start()));
    const auto running = [&] {
        Sleep(100);
        const auto stats = core.Sink().Stats();
        hr = stats.lastError;
        wprintf(L"running %ls submitted=%llu starts=%llu hr=%08lx\n", core.EndpointId().c_str(),
                stats.submittedFrames, stats.clientStarts, hr);
        return SUCCEEDED(hr) && stats.submittedBuffers >= 2 && stats.clientStarts &&
            core.ShouldSuppressNative() && core.MediaGeneration() == 17 &&
            core.SinkState() == WasapiSinkState::Running;
    };
    CHECK(running());
    CHECK(core.SwitchEndpoint(first) == S_FALSE);
    CHECK((hr = core.SwitchEndpoint(second)) == S_OK && core.EndpointId() == second);
    CHECK(running());
    core.PauseEndpoint();
    CHECK(core.SinkState() == WasapiSinkState::Open);
    const auto pending = core.PendingSourceFrames();
    CHECK((hr = core.SwitchEndpoint(first)) == S_OK);
    CHECK(core.SinkState() == WasapiSinkState::Open && core.ShouldSuppressNative());
    CHECK(core.Sink().Stats().clientStarts == 0 && core.PendingSourceFrames() == pending);
    CHECK(SUCCEEDED(hr = core.ResumeEndpoint()));
    CHECK(running());
    core.Disable();
    CHECK(!core.ShouldSuppressNative() && devices.DefaultId() == current);
    wprintf(L"PASS\n");
}
