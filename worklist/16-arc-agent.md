# 16 Console agent

The agent runs in the console session. It reports monitors and encoders, runs capture and encoding for each display, applies input, and owns the clipboard, sound and microphone.

See [native/agent/main.cpp](../native/agent/main.cpp) and [native/console/display_stream.hpp](../native/console/display_stream.hpp).

## Work and verification

- [ ] Run multiple displays, handle lock and unlock, restart after device loss and release resources on shutdown on real hardware.
