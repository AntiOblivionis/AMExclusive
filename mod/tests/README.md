# Output device selection

Run the portable selection tests from `mod` with a C++20 compiler:

```sh
c++ -std=c++20 -Isrc tests/OutputDeviceSelectionTest.cpp -o output-device-test
./output-device-test
```

For a Windows playback check, lower the hardware volume and connect two outputs.

1. Leave **Automatic** selected. Verify the original Apple Music route.
2. During playback, select a different DAC. Verify that uninterrupted playback stays on the original device. Seek within the same track and confirm playback resumes on the new DAC. Repeat the test by switching tracks instead of seeking. In both cases, check the reported output name and confirm the Windows default stays unchanged.
3. Restart Apple Music and the broker. Check the selection persists. Repeat after upgrading the installation.
4. Disconnect the selected DAC and refresh. Verify it appears unavailable and starting a song reports an error without switching to another device.
5. Reconnect it, refresh and retry. Then choose **Automatic** and check the next track uses the original route again.

# WASAPI drain hardware regression probe

Build explicitly (the target is excluded from normal builds):

```powershell
cmake --build <build-directory> --config Release --target am_exclusive_drain_probe
<build-directory>\Release\am_exclusive_drain_probe.exe --run-on-default-device
```

This acquires the current default render endpoint in exclusive mode and sends
only silence. Stop other playback first. The device must support stereo packed
24-bit and 16-bit PCM at 192, 96 and 44.1 kHz. Unsupported formats are reported
as failures, not skipped. It is deliberately not registered as an unattended
CTest.

The 36 cases cover empty, partial and full terminal packets, source starvation,
pause/resume during drain, initially empty sources, and producer notifications
as well as polling. The source rejects any request after its terminal packet.
Each case requires clock-certified completion without underruns or errors.

Motivation: on a C-Media-based USB endpoint (Fosi Audio DA2120C), end-of-stream
drains that followed a source starvation wait timed out intermittently (3-4 of
the 36 cases per run, always `wait=1` cases). The device loses its event/clock
cycle when a packet is released into a stopped, previously run exclusive
stream: IAudioClock parks below the committed end-of-stream position and the
drain can only fault. Restarting the preserved endpoint queue before releasing
the next packet (with a readiness check first, so the restarted stream is
filled on the same wake) made all 36 cases pass repeatedly on the same
hardware.

These are transport/control tests. They do not establish audible correctness
or Apple Music lifecycle behavior.
