# 16 Console agent

DisplayStream schedules capture and encoding for one output. The console libraries provide audio, input, cursor and priority support.

See [native/console/display_stream.hpp](../native/console/display_stream.hpp).

## Work and verification

- [ ] Bind the process to its launch, report capabilities and monitors, handle topology changes and deliver media and commands through the agent link.
- [ ] Run multiple displays, handle lock and unlock, restart after device loss and release resources on shutdown.
- [ ] Wire clipboard ownership, physical restore shortcut, full-screen application signals, game-mode settings and unresponsive application notices.
