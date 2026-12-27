# 15 Windows input

The console injector maps keys, text, pointers and contacts to the active desktop. Device state belongs to the current controller.

See [native/console/console_input.hpp](../native/console/console_input.hpp).

## Work and verification

- [ ] Check capitalization immediately after a space, Unicode bursts, modifier release and event order in a text editor. Verify absolute and relative movement across displays.
- [ ] Test pen, touch, controller feedback, secure attention and workstation locking. Release held input on detach or desktop change.
