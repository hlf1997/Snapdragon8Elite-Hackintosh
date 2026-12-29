// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import Foundation
import SwiftUI

private let overlayDebugEnabled =
    ProcessInfo.processInfo.environment["PIANO_TOUCHID_OVERLAY_DEBUG"] == "1"

private func overlayLog(_ message: String) {
    guard overlayDebugEnabled else { return }
    let line = "[\(ISO8601DateFormatter().string(from: Date()))] \(message)\n"
    let path = "/tmp/piano-touchid-overlay.log"
    if let data = line.data(using: .utf8) {
        if let fh = FileHandle(forWritingAtPath: path) {
            fh.seekToEndOfFile()
            fh.write(data)
            try? fh.close()
        } else {
            FileManager.default.createFile(atPath: path, contents: data)
        }
    }
}

private func findFirstScrollView(in view: NSView) -> NSScrollView? {
    if let sv = view as? NSScrollView { return sv }
    for child in view.subviews {
        if let found = findFirstScrollView(in: child) { return found }
    }
    return nil
}

private func hideBackgroundEffectViews(in view: NSView) {
    let cls = NSStringFromClass(type(of: view))
    if cls.contains("ScrollViewContentBackgroundView") || view is NSVisualEffectView {
        view.isHidden = true
        return
    }
    for child in view.subviews {
        hideBackgroundEffectViews(in: child)
    }
}

private func isHelpButton(_ view: NSView) -> Bool {
    if let btn = view as? NSButton {
        if btn.bezelStyle == .helpButton { return true }
        let title = btn.title.trimmingCharacters(in: .whitespacesAndNewlines)
        if title == "?" { return true }
        let ax = (btn.accessibilityIdentifier() + " " + (btn.accessibilityLabel() ?? "") + " " + (btn.accessibilityTitle() ?? "")).lowercased()
        if ax.contains("help") || ax.contains("帮助") { return true }
    }
    return false
}

private func findAndHideHelpButtons(in view: NSView, relativeTo root: NSView, dump: Bool, depth: Int = 0) -> CGFloat? {
    var minHelpY: CGFloat? = nil
    if dump && depth <= 8 {
        let indent = String(repeating: "  ", count: depth)
        let cls = NSStringFromClass(type(of: view))
        var extra = ""
        if let btn = view as? NSButton {
            extra = " [NSButton bezel=\(btn.bezelStyle.rawValue) title='\(btn.title)' ax='\(btn.accessibilityLabel() ?? "")']"
        }
        overlayLog("\(indent)\(cls) frame=\(NSStringFromRect(view.frame)) hidden=\(view.isHidden)\(extra)")
    }
    if isHelpButton(view) {
        view.isHidden = true
        if let btn = view as? NSButton { btn.isEnabled = false }
        if let parent = view.superview,
           NSStringFromClass(type(of: parent)).contains("AppKitHelpButton") {
            parent.isHidden = true
        }
        let rectInRoot = view.convert(view.bounds, to: root)
        let topY = root.isFlipped ? rectInRoot.minY : (root.bounds.height - rectInRoot.maxY)
        minHelpY = topY
    }
    for child in view.subviews {
        if let childY = findAndHideHelpButtons(in: child, relativeTo: root, dump: dump, depth: depth + 1) {
            minHelpY = min(minHelpY ?? childY, childY)
        }
    }
    return minHelpY
}

@MainActor
private final class FlippedDocumentView: NSView {
    override var isFlipped: Bool { true }
}

@MainActor
private final class PianoTouchIDUnifiedContainer: NSView {
    let scrollView = NSScrollView()
    let docView = FlippedDocumentView()
    var fpHost: NSHostingView<SettingsView>!
    let nativeContainer = NSView()
    let model: FingerprintModel
    private weak var nativeScroll: NSScrollView?
    private var reportedFpHeight: CGFloat = 680
    private var lastWidth: CGFloat = 0
    private var lastFpHeight: CGFloat = 0
    private var lastNativeHeight: CGFloat = 0
    private var lastViewportHeight: CGFloat = 0
    private var didScrollToTop = false
    private var didDumpNativeTree = false
    private var relayoutScheduled = false
    private var observers: [NSObjectProtocol] = []

    init(frame: NSRect, nativeSubviews: [NSView], verticalInsets: NSEdgeInsets) {
        let m = FingerprintModel()
        self.model = m
        super.init(frame: frame)
        translatesAutoresizingMaskIntoConstraints = false

        let host = NSHostingView(rootView: SettingsView(model: m, embedded: true, onHeightChange: { [weak self] h in
            MainActor.assumeIsolated {
                guard let self, h.isFinite, h > 100 else { return }
                let rounded = ceil(h)
                if abs(rounded - self.reportedFpHeight) >= 2 {
                    self.reportedFpHeight = rounded
                    self.scheduleRelayout(force: false)
                }
            }
        }))
        host.sizingOptions = []
        self.fpHost = host

        scrollView.translatesAutoresizingMaskIntoConstraints = false
        scrollView.drawsBackground = false
        scrollView.hasVerticalScroller = true
        scrollView.hasHorizontalScroller = false
        scrollView.autohidesScrollers = true
        scrollView.borderType = .noBorder
        scrollView.automaticallyAdjustsContentInsets = false
        scrollView.contentInsets = NSEdgeInsets(top: verticalInsets.top, left: 0, bottom: verticalInsets.bottom, right: 0)
        scrollView.documentView = docView
        addSubview(scrollView)

        NSLayoutConstraint.activate([
            scrollView.topAnchor.constraint(equalTo: topAnchor),
            scrollView.leadingAnchor.constraint(equalTo: leadingAnchor),
            scrollView.trailingAnchor.constraint(equalTo: trailingAnchor),
            scrollView.bottomAnchor.constraint(equalTo: bottomAnchor),
        ])

        docView.translatesAutoresizingMaskIntoConstraints = true
        nativeContainer.translatesAutoresizingMaskIntoConstraints = true
        nativeContainer.wantsLayer = true
        nativeContainer.layer?.masksToBounds = true
        fpHost.translatesAutoresizingMaskIntoConstraints = true
        // Native macOS Password section on TOP (fixed height, never overlaps);
        // Xiaomi Touch ID & Fingerprint management directly BELOW.
        docView.addSubview(nativeContainer)
        docView.addSubview(fpHost)

        for v in nativeSubviews {
            v.removeFromSuperview()
            v.translatesAutoresizingMaskIntoConstraints = true
            v.autoresizingMask = [.width, .height]
            nativeContainer.addSubview(v)
            if nativeScroll == nil {
                nativeScroll = findFirstScrollView(in: v)
            }
        }
        if let nsv = nativeScroll {
            nsv.hasVerticalScroller = false
            nsv.hasHorizontalScroller = false
            nsv.drawsBackground = false
            nsv.automaticallyAdjustsContentInsets = false
            nsv.contentInsets = NSEdgeInsetsZero
            hideBackgroundEffectViews(in: nsv)
        }

        scrollView.postsFrameChangedNotifications = true
        let nc = NotificationCenter.default
        observers.append(nc.addObserver(forName: NSView.frameDidChangeNotification, object: scrollView, queue: .main) { [weak self] _ in
            MainActor.assumeIsolated { self?.scheduleRelayout(force: false) }
        })

        m.refresh()
        scheduleRelayout(force: true)
    }

    required init?(coder: NSCoder) { nil }

    deinit {
        for tok in observers {
            NotificationCenter.default.removeObserver(tok)
        }
    }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        if window != nil {
            model.refresh()
            scheduleRelayout(force: true)
        }
    }

    private func measureNativeHeight() -> CGFloat {
        if let nsv = nativeScroll, let ndoc = nsv.documentView {
            let dump = overlayDebugEnabled && !didDumpNativeTree
            didDumpNativeTree = true
            let helpY = findAndHideHelpButtons(in: ndoc, relativeTo: ndoc, dump: dump)
            let rawH = ndoc.frame.height
            if let helpY, helpY >= 48 && helpY <= rawH {
                // Trim off Apple's bottom "?" help-button row cleanly so it never floats in the middle of the page.
                return ceil(helpY) - 6
            }
            if rawH >= 100 && rawH <= 600 {
                // Fallback if "?" is rendered inside SwiftUI DisplayList rather than an NSButton:
                // Apple's bottom help-button row + bottom padding is ~46 pt.
                return ceil(rawH) - 46
            }
            if rawH >= 50 && rawH < 100 {
                return ceil(rawH)
            }
        }
        return 74
    }

    func scheduleRelayout(force: Bool) {
        if relayoutScheduled && !force { return }
        relayoutScheduled = true
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            self.relayoutScheduled = false
            self.performRelayout(force: force)
        }
    }

    private func performRelayout(force: Bool) {
        let ci = scrollView.contentInsets
        let width = max(scrollView.contentView.bounds.width, bounds.width)
        let viewportH = max(scrollView.contentView.bounds.height - ci.top - ci.bottom, bounds.height - ci.top - ci.bottom)
        guard width > 120 else { return }

        let nativeHeight = measureNativeHeight()
        let fpHeight = max(reportedFpHeight, 420)

        if !force &&
            abs(width - lastWidth) < 1 &&
            abs(fpHeight - lastFpHeight) < 2 &&
            abs(nativeHeight - lastNativeHeight) < 2 &&
            abs(viewportH - lastViewportHeight) < 2 {
            return
        }

        lastWidth = width
        lastFpHeight = fpHeight
        lastNativeHeight = nativeHeight
        lastViewportHeight = viewportH

        let totalHeight = max(viewportH, nativeHeight + fpHeight)
        docView.frame = NSRect(x: 0, y: 0, width: width, height: totalHeight)
        nativeContainer.frame = NSRect(x: 0, y: 0, width: width, height: nativeHeight)
        for v in nativeContainer.subviews {
            if v.frame != nativeContainer.bounds {
                v.frame = nativeContainer.bounds
            }
        }
        fpHost.frame = NSRect(x: 0, y: nativeHeight, width: width, height: fpHeight)

        if !didScrollToTop {
            didScrollToTop = true
            scrollView.contentView.scroll(to: NSPoint(x: 0, y: -ci.top))
            scrollView.reflectScrolledClipView(scrollView.contentView)
            overlayLog("relayout initial: width=\(width) viewportH=\(viewportH) nativeTopH=\(nativeHeight) fpBelowH=\(fpHeight) totalH=\(totalHeight)")
        } else {
            overlayLog("relayout updated: width=\(width) nativeTopH=\(nativeHeight) fpBelowH=\(fpHeight) totalH=\(totalHeight)")
        }
    }
}

@MainActor
private final class TouchIDSettingsInjector {
    static let shared = TouchIDSettingsInjector()
    private var scanTimer: Timer?
    private weak var wrappedWindow: NSWindow?
    private weak var container: PianoTouchIDUnifiedContainer?
    private var observers: [NSObjectProtocol] = []

    func start() {
        overlayLog("bootstrap started pid=\(getpid()) uid=\(getuid())")
        let nc = NotificationCenter.default
        for name in [
            NSWindow.didBecomeKeyNotification,
            NSWindow.didExposeNotification,
            NSWindow.didResizeNotification,
            NSApplication.didFinishLaunchingNotification,
        ] {
            let tok = nc.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                MainActor.assumeIsolated { self?.tryAttach() }
            }
            observers.append(tok)
        }
        scanTimer = Timer.scheduledTimer(withTimeInterval: 0.2, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated { self?.tryAttach() }
        }
        tryAttach()
    }

    private func tryAttach() {
        if let win = wrappedWindow, let cont = container, cont.superview != nil, win.contentView != nil {
            scanTimer?.invalidate()
            scanTimer = nil
            return
        }
        for win in NSApp.windows {
            guard win.sheetParent == nil else { continue }
            guard win.level.rawValue < NSWindow.Level.popUpMenu.rawValue else { continue }
            guard let content = win.contentView else { continue }
            guard content.bounds.width >= 260 && content.bounds.height >= 120 else { continue }
            guard !content.subviews.isEmpty else { continue }
            if let existing = content.subviews.first(where: { $0 is PianoTouchIDUnifiedContainer }) as? PianoTouchIDUnifiedContainer {
                wrappedWindow = win
                container = existing
                scanTimer?.invalidate()
                scanTimer = nil
                return
            }

            let sa = content.safeAreaInsets
            let existing = content.subviews
            let verticalInsets = NSEdgeInsets(top: sa.top, left: 0, bottom: sa.bottom, right: 0)
            let unified = PianoTouchIDUnifiedContainer(frame: content.bounds, nativeSubviews: existing, verticalInsets: verticalInsets)
            content.addSubview(unified)
            NSLayoutConstraint.activate([
                unified.topAnchor.constraint(equalTo: content.topAnchor),
                unified.leadingAnchor.constraint(equalTo: content.safeAreaLayoutGuide.leadingAnchor),
                unified.trailingAnchor.constraint(equalTo: content.safeAreaLayoutGuide.trailingAnchor),
                unified.bottomAnchor.constraint(equalTo: content.bottomAnchor),
            ])
            unified.scheduleRelayout(force: true)

            wrappedWindow = win
            container = unified
            scanTimer?.invalidate()
            scanTimer = nil
            overlayLog("attached PianoTouchIDUnifiedContainer successfully (password top, fingerprint below)")
            return
        }
    }
}

@_cdecl("piano_touchid_settings_bootstrap")
public func piano_touchid_settings_bootstrap() {
    DispatchQueue.main.async {
        TouchIDSettingsInjector.shared.start()
    }
}
