# 05 Clipboard

Offers, format selection, text and HTML handling, limits and transfer state live in the core. The operating system owns delayed format requests.

See [native/core/clipboard.hpp](../native/core/clipboard.hpp).

## Work and verification

- [ ] Wire Windows ownership, sensitive markers, requesting-app information, image conversion and delayed rendering. Test simultaneous changes and loop suppression in both directions.
- [ ] Check size limits, cancellation, pacing during motion, blocked writes and expiry of clipboard file offers.
