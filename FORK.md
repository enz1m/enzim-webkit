# Fork provenance

- Upstream: https://github.com/WebKit/WebKit
- Upstream base: `b74592135f6378beaeec14c85c8fa2937a30473b` (`324516@main`, development version 2.55.0).
- Maintainer: Bernard, [enz1m](https://github.com/enz1m).

The `enzim` branch descends directly from the original WebKit commit recorded
above. Its original upstream ancestry and authorship are retained, followed by
separate signed downstream commits. `upstream/wpe-2.55` points to that original
upstream base. The GitHub repository belongs to the `WebKit/WebKit` fork network.

## Downstream scope

- WPE embedding APIs, permissions, accessibility, clipboard and inspector support.
- GPU composition, buffer ownership, hidden-page resource release and bounded caches.
- Font matching, canvas rendering, CSS invalidation and resource discovery.
- Network scheduling, process preparation and background memory management.
- GStreamer playback, screen capture, audio output selection and WebRTC integration.

Rust bindings and the enzUI adapter belong in `enzim-webkit-rs`. Native dependency
recipes and runtime packaging belong in `enzim-webkit-flatpak`. The Rust
repository's `runtime/engine.json` selects the engine source and compatible builds.

Upstream component licenses, authorship and file notices are retained. Downstream
commit authorship does not replace the notices in imported or modified files.

## Upstream backports

The fork stays on its `324516@main` base between rebases. Security and crash
fixes that upstream backports to `webkitglib/2.54` are cherry-picked on top with
`git cherry-pick -x`, keeping the original authorship. When the base already
contains an equivalent `main` commit, the `main` commit is used; fixes still
limited to the Safari branch are taken from `webkitglib/2.54`. A commit that needed
adapting to this base ends with a `Backport note`.

Downstream changes later merged upstream are reverted in favour of the upstream
commit. The spare web process per data store and the timed-out idle callback
fix were replaced this way in December 2026. The WPE default that enables
`requestIdleCallback` remains.
