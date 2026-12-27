# 18 Mac client and probe

The Swift app uses the C API for direct and brokered connections, media, input, sharing and session status. The command-line probe exercises connection setup.

See [native/client/desktoparc.h](../native/client/desktoparc.h).

## Work and verification

- [ ] Verify trust, ordinary and paired sign-in, automatic reconnect, display changes, Command shortcuts, pointer shapes and microphone routing against a Windows host.
- [ ] Check clipboard formats, file transfers both ways, cancellation and reconnection with work pending. Verify network changes and shutdown.
- [ ] Decide which command-line checks need a dedicated probe mode for scripted input, capture, file transfer, display selection and interruption. The current CLI covers setup, sign-in and video.
