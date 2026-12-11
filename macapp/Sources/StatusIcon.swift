import AppKit

enum IconState { case stopped, starting, running, error }

/// The menu bar icon: the Astrala mark (two four-point stars) as a template image, with a small state badge.
/// Template images follow the light/dark menu bar automatically.
enum StatusIcon {
    static func image(_ state: IconState) -> NSImage {
        let size = NSSize(width: 20, height: 18)
        let img = NSImage(size: size, flipped: true) { _ in
            let alpha: CGFloat = state == .stopped ? 0.45 : 1.0
            NSColor.black.withAlphaComponent(alpha).setFill()
            // big star (mark.svg path scaled from a 64-unit box to 18 points)
            let s: CGFloat = 18.0 / 64.0
            func p(_ x: CGFloat, _ y: CGFloat) -> NSPoint { NSPoint(x: x * s, y: y * s) }
            let big = NSBezierPath()
            big.move(to: p(25.5, 5))
            big.curve(to: p(46.5, 29), controlPoint1: p(29.9, 24.6), controlPoint2: p(29.9, 24.6))
            big.curve(to: p(25.5, 62), controlPoint1: p(29.9, 33.4), controlPoint2: p(29.9, 33.4))
            big.curve(to: p(4.5, 29), controlPoint1: p(21.1, 33.4), controlPoint2: p(21.1, 33.4))
            big.curve(to: p(25.5, 5), controlPoint1: p(21.1, 24.6), controlPoint2: p(21.1, 24.6))
            big.close(); big.fill()
            let small = NSBezierPath()
            small.move(to: p(49.5, 2))
            small.curve(to: p(59.5, 12), controlPoint1: p(51.2, 10.3), controlPoint2: p(51.2, 10.3))
            small.curve(to: p(49.5, 22), controlPoint1: p(51.2, 13.7), controlPoint2: p(51.2, 13.7))
            small.curve(to: p(39.5, 12), controlPoint1: p(47.8, 13.7), controlPoint2: p(47.8, 13.7))
            small.curve(to: p(49.5, 2), controlPoint1: p(47.8, 10.3), controlPoint2: p(47.8, 10.3))
            small.close(); small.fill()
            // state badge, bottom right
            let badge = NSRect(x: 13, y: 11, width: 6, height: 6)
            NSColor.black.setFill(); NSColor.black.setStroke()
            switch state {
            case .running:
                NSBezierPath(ovalIn: badge).fill()
            case .starting:
                let ring = NSBezierPath(ovalIn: badge.insetBy(dx: 0.75, dy: 0.75)); ring.lineWidth = 1.5; ring.stroke()
            case .error:
                let x = NSBezierPath(); x.lineWidth = 1.6
                x.move(to: NSPoint(x: badge.minX, y: badge.minY)); x.line(to: NSPoint(x: badge.maxX, y: badge.maxY))
                x.move(to: NSPoint(x: badge.maxX, y: badge.minY)); x.line(to: NSPoint(x: badge.minX, y: badge.maxY))
                x.stroke()
            case .stopped:
                break
            }
            return true
        }
        img.isTemplate = true
        return img
    }
}
