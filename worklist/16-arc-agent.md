# 16 Console agent

The agent runs in the console session. It reports monitors and encoders, runs capture and encoding for each display, applies input, and owns the clipboard, sound and microphone.

See [native/agent/main.cpp](../native/agent/main.cpp) and [native/console/display_stream.hpp](../native/console/display_stream.hpp).

## Work and verification

- [ ] Forward the cursor shape and position, capture hints and lock key state to the client. The agent reports them, and the service drops them.
- [ ] Name the application that set a display resolution. Report when input targets an unresponsive application and when it responds again.
- [ ] Run multiple displays, handle lock and unlock, restart after device loss and release resources on shutdown on real hardware.
