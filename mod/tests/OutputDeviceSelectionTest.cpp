#include "OutputDeviceSelection.h"

#include <cassert>

using namespace ammod::audio;

static_assert(CanSaveEndpointId(L""));
static_assert(CanSaveEndpointId(L"{0.0.0.00000000}.{feaa1c93-58c2-46f5-9980-1ea451f2cbff}"));
static_assert(!CanSaveEndpointId(L"abc\r\nmode=probe"));
static_assert(!CanSaveEndpointId(L"\"quoted\""));
static_assert(!CanSaveEndpointId(std::wstring_view(L"a\0b", 3)));
static_assert(OutputEndpoint(L"", L"") == L"");
static_assert(OutputEndpoint(L"", L"native") == L"native");
static_assert(OutputEndpoint(L"dac", L"native") == L"dac");
static_assert(OutputEndpoint(L"dac", L"") == L"dac");

int main() {
    assert(CanSaveEndpointId(std::wstring(kOutputDeviceIdChars - 1, L'x')));
    assert(!CanSaveEndpointId(std::wstring(kOutputDeviceIdChars, L'x')));

    std::vector<OutputDevice> devices{{L"a", L"USB DAC"}, {L"b", L"USB DAC"}};
    assert(SelectedOutputIndex(devices, L"") == 0);
    assert(SelectedOutputIndex(devices, L"b") == 2);
    std::swap(devices[0], devices[1]);
    assert(SelectedOutputIndex(devices, L"b") == 1);
    devices.erase(devices.begin());
    assert(SelectedOutputIndex(devices, L"b") == devices.size() + 1);
    devices.clear();
    assert(SelectedOutputIndex(devices, L"b") == 1);
    assert(SelectedOutputIndex(devices, L"") == 0);
}
