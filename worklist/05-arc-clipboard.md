# 05 Clipboard

Offers, format selection, text and HTML handling, limits and transfer state live in the core. On Windows the console agent owns the clipboard, converts images, respects sensitive markers and renders formats on request.

See [native/core/clipboard.hpp](../native/core/clipboard.hpp) and [native/agent/clipboard_window.cpp](../native/agent/clipboard_window.cpp).

## Work and verification

- [ ] Name the requesting application in the log and the audit entry of a delayed request.
- [ ] Test simultaneous changes and loop suppression in both directions with real applications.
- [ ] Check size limits, cancellation, pacing during motion, blocked writes and expiry of clipboard file offers.
