// SPDX-License-Identifier: MPL-2.0

import AppKit

/// Places one video view per streamed host display the way the host
/// arranges its monitors, scaled to fit. With one display, its view fills
/// the whole area.
@MainActor
final class DisplayArrangementView: NSView {
    /// The views in the order of the display numbers of the stream.
    let videoViews: [VideoView]
    /// The host's monitor rectangles in pixels, one per streamed display.
    var arrangement: [CGRect] = [] {
        didSet { arrange() }
    }

    init(videoViews: [VideoView]) {
        self.videoViews = videoViews
        super.init(frame: .zero)
        for view in videoViews {
            addSubview(view)
        }
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) is not used")
    }

    override var isFlipped: Bool { true }

    override func resizeSubviews(withOldSize oldSize: NSSize) {
        arrange()
    }

    /// Takes back a view that showed in a window of its own.
    func reclaim(_ view: VideoView) {
        addSubview(view)
        arrange()
    }

    /// Arranges the views this view holds. Views in windows of their own stay as they are.
    private func arrange() {
        for (position, view) in videoViews.enumerated() where view.superview === self {
            view.isHidden = position > 0 && position >= arrangement.count
        }
        guard arrangement.count > 1 else {
            videoViews[0].frame = bounds
            return
        }
        let union = arrangement.dropFirst().reduce(arrangement[0]) { $0.union($1) }
        let scale = min(bounds.width / union.width, bounds.height / union.height)
        let origin = CGPoint(
            x: bounds.midX - union.width * scale / 2,
            y: bounds.midY - union.height * scale / 2
        )
        for (rect, view) in zip(arrangement, videoViews) where view.superview === self {
            view.frame = backingAlignedRect(
                CGRect(
                    x: origin.x + (rect.minX - union.minX) * scale,
                    y: origin.y + (rect.minY - union.minY) * scale,
                    width: rect.width * scale,
                    height: rect.height * scale
                ),
                options: .alignAllEdgesNearest
            )
        }
    }
}
