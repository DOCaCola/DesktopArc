# 06 Audio and microphone

The core handles Opus. The console manages output capture, endpoint changes and microphone playback.

See [native/console/console_audio.hpp](../native/console/console_audio.hpp).

## Work and verification

- [ ] Exercise stereo and multichannel negotiation, mute and endpoint removal while streaming on real machines.
- [ ] Verify microphone redirection to the selected Windows endpoint and stop it on loss of session access.
