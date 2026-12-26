#pragma once

#include <guiddef.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Resolved WinRT COM interface IID + vtable slot (0-based, >= 6 after IInspectable).
// Populated at runtime from Apple Music's installed WinMD metadata by member name
// and verified ECMA-335 method signature, eliminating hardcoded private IIDs and
// version-specific vtable layouts.
typedef struct AmWinRtMethodBinding {
    GUID iid;
    uint32_t vtableSlot;
    bool valid;
} AmWinRtMethodBinding;

typedef struct AmWinRtPlaybackBindings {
    AmWinRtMethodBinding playerCurrent;    // static AMP.Services.Player.get_Current() -> class
    AmWinRtMethodBinding playerState;      // instance Player.get_PlayerState() -> class
    AmWinRtMethodBinding nowPlayingItem;   // instance Player.get_NowPlayingItem() -> class
    AmWinRtMethodBinding isPlaying;        // instance PlayerState.get_IsPlaying() -> bool
    AmWinRtMethodBinding isPaused;         // instance PlayerState.get_IsPaused() -> bool
    AmWinRtMethodBinding playQueueItemId;  // instance NowPlayingItem.get_PlayQueueItemID() -> uint64
} AmWinRtPlaybackBindings;

// Resolves all playback observation bindings by name from the installed WinMD
// metadata. When winmdDirectoryOverride is NULL, resolves via RoGetMetaDataFile
// and falls back to the host process executable directory.
bool AmResolveWinRtPlaybackBindings(const wchar_t* winmdDirectoryOverride,
                                    AmWinRtPlaybackBindings* outBindings);

#ifdef __cplusplus
}
#endif
