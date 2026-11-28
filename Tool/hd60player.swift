// SPDX-License-Identifier: GPL-2.0-only
//
// hd60player: shows the Elgato HD60 Pro's HDMI input live in a window.
//
// The HD60Probe driver keeps the card streaming and acknowledges its events. The card's hardware H.264
// encoder writes each frame into one of four shared-memory slots; this app finds the frames there and
// hands them to AVSampleBufferDisplayLayer, which decodes with the Mac's video hardware.
//
//   hd60player            open the window and start streaming (Cmd-Q or close the window to stop)

import AppKit
import AVFoundation
import CoreMedia
import Foundation
import IOKit

func log(_ s: String) { FileHandle.standardError.write(Data((s + "\n").utf8)) }

// MARK: - Driver connection

final class Card {
    var conn: io_connect_t = 0
    var pool: UnsafeMutableRawPointer?
    var width = 0, height = 0, fps = 0
    var h264Base = 0, h264Stride = 0, slotSize = 0, audioBase = 0x6000000

    func open() -> String? {
        let svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("HD60Probe"))
        guard svc != 0 else { return "HD60Probe driver not found (card connected? driver active?)" }
        let kr = IOServiceOpen(svc, mach_task_self_, 0, &conn)
        return kr == KERN_SUCCESS ? nil : String(format: "IOServiceOpen failed: 0x%x", kr)
    }

    @discardableResult
    func call(_ selector: UInt32, input: [UInt64] = []) -> (kern_return_t, [UInt64]) {
        var out = [UInt64](repeating: 0, count: 16)
        var outCount: UInt32 = 16
        var inp = input
        let kr = IOConnectCallScalarMethod(conn, selector, &inp, UInt32(inp.count), &out, &outCount)
        return (kr, out)
    }

    var quality: UInt64 = UInt64(ProcessInfo.processInfo.environment["HD60_QP"] ?? "") ?? 6

    func start() -> String? {
        let (kr, out) = call(1, input: [quality])
        guard kr == KERN_SUCCESS, out[0] == 1 else {
            return String(format: "could not start streaming (0x%x). Is a supported source connected (progressive, 480p to 1080p, 23-62 Hz)?", kr)
        }
        width = Int(out[1]); height = Int(out[2]); fps = Int(out[3]); irqMode = out[9] == 1
        h264Base = Int(out[5]); h264Stride = Int(out[6]); slotSize = Int(out[7]); if out[8] != 0 { audioBase = Int(out[8]) }
        var addr: mach_vm_address_t = 0
        var size: mach_vm_size_t = 0
        let mk = IOConnectMapMemory64(conn, 0, mach_task_self_, &addr, &size, UInt32(kIOMapAnywhere))
        guard mk == KERN_SUCCESS else { return String(format: "mapping the frame pool failed: 0x%x", mk) }
        // Every slot read below must lie inside the mapping: H.264 slots (4 x stride, payload from +4096 up to
        // slotSize) and the audio window (4 x 0x2000 on channel 0).
        let need = max(h264Base + 4 * h264Stride, audioBase + 4 * 0x2000)
        guard h264Stride > 4096 + 65536, slotSize > 4096, slotSize <= h264Stride, need <= Int(size) else {
            IOConnectUnmapMemory64(conn, 0, mach_task_self_, addr)
            return String(format: "the driver's frame pool layout is not what this player expects (pool 0x%llx bytes)", size)
        }
        pool = UnsafeMutableRawPointer(bitPattern: UInt(addr))
        return nil
    }

    func stop() {
        if conn != 0 { call(2) }
    }

    // Interrupt mode: the driver pushes each card event as an async notification; we queue them here.
    var irqMode = false
    private var notifyPort: IONotificationPortRef?
    private let evLock = NSLock()
    private var evQueue: [[UInt64]] = []
    private let evSem = DispatchSemaphore(value: 0)

    fileprivate func push(_ ev: [UInt64]) {
        evLock.lock(); evQueue.append(ev); evLock.unlock()
        evSem.signal()
    }

    /// Ask the driver for event notifications (selector 7, async). Must be called before start().
    func subscribe() -> Bool {
        guard let port = IONotificationPortCreate(kIOMainPortDefault) else { return false }
        notifyPort = port
        IONotificationPortSetDispatchQueue(port, DispatchQueue(label: "hd60.notify", qos: .userInteractive))
        let cb: IOAsyncCallback = { refcon, _, args, count in
            guard let refcon, let args else { return }
            let card = Unmanaged<Card>.fromOpaque(refcon).takeUnretainedValue()
            var ev = [UInt64](repeating: 0, count: 16)
            for i in 0..<Int(min(count, 16)) { ev[i] = UInt64(UInt(bitPattern: args[i])) }
            card.push(ev)
        }
        var ref = [io_user_reference_t](repeating: 0, count: 8)                // kOSAsyncRef64Count
        ref[1] = io_user_reference_t(UInt(bitPattern: unsafeBitCast(cb, to: UnsafeRawPointer.self)))           // kIOAsyncCalloutFuncIndex
        ref[2] = io_user_reference_t(UInt(bitPattern: Unmanaged.passUnretained(self).toOpaque()))            // kIOAsyncCalloutRefconIndex
        var out = [UInt64](repeating: 0, count: 16)
        var oc: UInt32 = 16
        let kr = IOConnectCallAsyncScalarMethod(conn, 7, IONotificationPortGetMachPort(port), &ref, 8, nil, 0, &out, &oc)
        log("event notifications: \(kr == KERN_SUCCESS ? "subscribed" : String(format: "unavailable (0x%x)", kr))")
        return kr == KERN_SUCCESS
    }

    /// One card event (acknowledged by the driver), or a status (4 lost, 5 restored). nil on timeout.
    func waitEvent(ms: UInt64) -> [UInt64]? {
        if irqMode {
            if evSem.wait(timeout: .now() + .milliseconds(Int(ms))) == .timedOut { return nil }
            evLock.lock(); defer { evLock.unlock() }
            return evQueue.isEmpty ? nil : evQueue.removeFirst()
        }
        let (kr, out) = call(3, input: [ms])
        if kr != KERN_SUCCESS { return [99, UInt64(UInt32(bitPattern: kr))] }
        return out[0] == 0 ? nil : out
    }

    func clearEvents() {
        evLock.lock(); evQueue.removeAll(); evLock.unlock()
        while evSem.wait(timeout: .now()) == .success {}
    }
}

// MARK: - H.264 -> display layer

final class H264Display {
    let layer = AVSampleBufferDisplayLayer()
    private var format: CMVideoFormatDescription?
    private var sps: Data?, pps: Data?
    private(set) var submitted = 0
    private var sawIDR = false

    /// A frame was dropped: hold dependent frames until the next keyframe.
    func waitForKeyframe() { sawIDR = false }

    /// Forget the stream (after a restart): wait for a new SPS/PPS and keyframe.
    func reset() {
        sps = nil; pps = nil; format = nil; sawIDR = false
        DispatchQueue.main.async { self.layer.sampleBufferRenderer.flush() }
    }

    init() {
        layer.videoGravity = .resizeAspect
        layer.backgroundColor = NSColor.black.cgColor
    }

    /// Split Annex B into NAL units (without start codes).
    static func nals(_ d: UnsafeBufferPointer<UInt8>) -> [UnsafeBufferPointer<UInt8>] {
        var starts: [(Int, Int)] = []      // (start code position, nal start)
        var i = 0
        while i + 3 <= d.count {
            if d[i] == 0 && d[i + 1] == 0 {
                if d[i + 2] == 1 { starts.append((i, i + 3)); i += 3; continue }
                if i + 4 <= d.count && d[i + 2] == 0 && d[i + 3] == 1 { starts.append((i, i + 4)); i += 4; continue }
            }
            i += 1
        }
        var out: [UnsafeBufferPointer<UInt8>] = []
        for (k, s) in starts.enumerated() {
            var end = k + 1 < starts.count ? starts[k + 1].0 : d.count
            while end > s.1 && d[end - 1] == 0 { end -= 1 }       // trailing zero bytes
            if end > s.1 { out.append(UnsafeBufferPointer(rebasing: d[s.1..<end])) }
        }
        return out
    }

    func submit(_ au: UnsafeBufferPointer<UInt8>) {
        var vcl: [UnsafeBufferPointer<UInt8>] = []
        var isIDR = false
        for n in H264Display.nals(au) {
            let type = n[0] & 0x1f
            switch type {
            case 7:
                let d = Data(n); if d != sps { sps = d; format = nil }
            case 8:
                let d = Data(n); if d != pps { pps = d; format = nil }
            case 1, 5:
                vcl.append(n); if type == 5 { isIDR = true }
            default: break
            }
        }
        guard !vcl.isEmpty else { return }
        if format == nil, let sps, let pps {
            sps.withUnsafeBytes { sp in pps.withUnsafeBytes { pp in
                let ptrs = [sp.bindMemory(to: UInt8.self).baseAddress!, pp.bindMemory(to: UInt8.self).baseAddress!]
                let sizes = [sps.count, pps.count]
                var f: CMVideoFormatDescription?
                let st = CMVideoFormatDescriptionCreateFromH264ParameterSets(
                    allocator: nil, parameterSetCount: 2, parameterSetPointers: ptrs, parameterSetSizes: sizes,
                    nalUnitHeaderLength: 4, formatDescriptionOut: &f)
                if st == noErr { format = f; log("format: \(CMVideoFormatDescriptionGetDimensions(f!))") }
            } }
        }
        guard let format else { return }
        if isIDR { sawIDR = true }
        guard sawIDR else { return }              // wait for a clean starting point

        var avcc = Data()
        for n in vcl {
            var len = UInt32(n.count).bigEndian
            avcc.append(Data(bytes: &len, count: 4))
            avcc.append(n)
        }
        var block: CMBlockBuffer?
        guard CMBlockBufferCreateWithMemoryBlock(allocator: nil, memoryBlock: nil, blockLength: avcc.count,
                                                 blockAllocator: nil, customBlockSource: nil, offsetToData: 0,
                                                 dataLength: avcc.count, flags: 0, blockBufferOut: &block) == noErr,
              let block else { return }
        _ = avcc.withUnsafeBytes {
            CMBlockBufferReplaceDataBytes(with: $0.baseAddress!, blockBuffer: block, offsetIntoDestination: 0, dataLength: avcc.count)
        }
        var timing = CMSampleTimingInfo(duration: .invalid,
                                        presentationTimeStamp: CMClockGetTime(CMClockGetHostTimeClock()),
                                        decodeTimeStamp: .invalid)
        var size = avcc.count
        var sb: CMSampleBuffer?
        guard CMSampleBufferCreateReady(allocator: nil, dataBuffer: block, formatDescription: format, sampleCount: 1,
                                        sampleTimingEntryCount: 1, sampleTimingArray: &timing,
                                        sampleSizeEntryCount: 1, sampleSizeArray: &size, sampleBufferOut: &sb) == noErr,
              let sb else { return }
        if let atts = CMSampleBufferGetSampleAttachmentsArray(sb, createIfNecessary: true),
           CFArrayGetCount(atts) > 0 {
            let d = unsafeBitCast(CFArrayGetValueAtIndex(atts, 0), to: CFMutableDictionary.self)
            CFDictionarySetValue(d, Unmanaged.passUnretained(kCMSampleAttachmentKey_DisplayImmediately).toOpaque(),
                                 Unmanaged.passUnretained(kCFBooleanTrue).toOpaque())
            if !isIDR {
                CFDictionarySetValue(d, Unmanaged.passUnretained(kCMSampleAttachmentKey_NotSync).toOpaque(),
                                     Unmanaged.passUnretained(kCFBooleanTrue).toOpaque())
            }
        }
        DispatchQueue.main.async {
            if self.layer.status == .failed {
                log("display layer failed: \(String(describing: self.layer.sampleBufferRenderer.error)); flushing")
                self.layer.flush()
                self.sawIDR = false
            }
            if self.layer.isReadyForMoreMediaData { self.layer.enqueue(sb) }
        }
        submitted += 1
    }
}

// MARK: - Audio

/// Plays the 48 kHz stereo 16-bit PCM the card delivers, in 4096-byte chunks (1024 frames, ~21 ms).
///
/// The engine stops whenever the output hardware changes (AirPods or headphones connected or removed, default
/// device picked in Sound settings) and posts AVAudioEngineConfigurationChange. We then build a fresh engine,
/// which binds to the current default output with that device's formats. Buffers queued on the old engine never
/// complete, so `pending` is reset and a generation number makes late completions not count.
final class AudioOut {
    private var engine = AVAudioEngine()
    private var node = AVAudioPlayerNode()
    private let format = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: 48000, channels: 2, interleaved: false)!
    private let lock = NSLock()
    private var pending = 0
    private var generation = 0
    private var restarting = false
    private var observer: NSObjectProtocol?
    private(set) var dropped = 0
    private(set) var peak: Float = 0
    var muted = false
    /// Sources differ a lot: a quiet one peaked at 0.14, MiSTer arcade cores reach 0.5-0.7. The default suits
    /// the loud ones; ↑/↓ adjust it and the choice is remembered. The limiter catches what goes over.
    var gain: Float = {
        let g = UserDefaults.standard.float(forKey: "audioGain")
        return g > 0 ? g : 1.5
    }() {
        didSet { UserDefaults.standard.set(gain, forKey: "audioGain") }
    }

    /// Soft limiter: linear up to the knee, then a tanh curve that approaches full scale without the harsh
    /// square-wave edges of hard clipping.
    private static let knee: Float = 0.75
    private static func limit(_ x: Float) -> Float {
        let m = abs(x)
        guard m > knee else { return x }
        let room = 1 - knee
        return (knee + room * tanh((m - knee) / room)) * (x < 0 ? -1 : 1)
    }

    init() { start() }

    deinit { if let observer { NotificationCenter.default.removeObserver(observer) } }

    /// Builds a new engine on the system default output and starts it. Main thread only.
    private func start() {
        // push() schedules under the lock, so once `restarting` is set nothing touches the node until we finish.
        // The lock is not held across node.stop(): it can run buffer completions, which take the lock.
        lock.lock(); restarting = true; generation += 1; pending = 0; lock.unlock()
        if let observer { NotificationCenter.default.removeObserver(observer) }
        engine.stop()
        node.stop()

        let e = AVAudioEngine(), n = AVAudioPlayerNode()
        e.attach(n)
        e.connect(n, to: e.mainMixerNode, format: format)
        observer = NotificationCenter.default.addObserver(
            forName: .AVAudioEngineConfigurationChange, object: e, queue: .main) { [weak self] _ in
            log("audio output changed, restarting")
            self?.start()
        }
        do { try e.start(); n.play() } catch { log("audio engine failed: \(error)") }

        lock.lock(); engine = e; node = n; restarting = false; lock.unlock()
    }

    func push(_ p: UnsafeRawPointer, bytes: Int) {
        let frames = bytes / 4
        guard frames > 0, let buf = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: AVAudioFrameCount(frames)) else { return }
        buf.frameLength = AVAudioFrameCount(frames)
        let src = p.assumingMemoryBound(to: Int16.self)
        let l = buf.floatChannelData![0], r = buf.floatChannelData![1]
        var pk: Float = 0
        for i in 0..<frames {
            let a = Float(src[i * 2]) / 32768, b = Float(src[i * 2 + 1]) / 32768
            pk = max(pk, abs(a), abs(b))
            let g = muted ? 0 : gain
            l[i] = Self.limit(a * g); r[i] = Self.limit(b * g)
        }
        lock.lock(); defer { lock.unlock() }
        peak = max(peak, pk)
        if restarting || pending > 8 { dropped += 1; return }          // keep latency bounded (~170 ms)
        let gen = generation
        if pending == 0 {
            // Ran dry (or just started): chunks arrive with jitter, so queue ~43 ms of silence ahead of this one.
            // Without the cushion every late chunk is an audible gap.
            if let pad = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: 2048) {
                pad.frameLength = 2048
                for c in 0..<2 { pad.floatChannelData![c].update(repeating: 0, count: 2048) }
                pending += 1
                node.scheduleBuffer(pad) { [weak self] in
                    guard let self else { return }
                    self.lock.lock(); if gen == self.generation { self.pending -= 1 }; self.lock.unlock()
                }
            }
        }
        pending += 1
        node.scheduleBuffer(buf) { [weak self] in
            guard let self else { return }
            self.lock.lock(); if gen == self.generation { self.pending -= 1 }; self.lock.unlock()
        }
    }

    func takePeak() -> Float { lock.lock(); defer { lock.unlock() }; let p = peak; peak = 0; return p }
}

// MARK: - Window

final class VideoView: NSView {
    let display: H264Display
    init(_ d: H264Display) {
        display = d
        super.init(frame: .zero)
        wantsLayer = true
        layer?.backgroundColor = NSColor.black.cgColor
        layer?.addSublayer(d.layer)
    }
    required init?(coder: NSCoder) { fatalError() }
    override func layout() {
        super.layout()
        CATransaction.begin(); CATransaction.setDisableActions(true)
        display.layer.frame = bounds
        CATransaction.commit()
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate, NSWindowDelegate {
    let card = Card()
    let display = H264Display()
    let audio = AudioOut()
    var window: NSWindow!
    var overlay: NSTextField!
    var running = true
    var restarts = 0

    // MARK: Window sizing

    enum Scale: Int { case actualPixels = 0, points100 = 1, points200 = 2, fit = 3 }
    var scale = Scale(rawValue: UserDefaults.standard.integer(forKey: "scaleMode")) ?? .actualPixels
    var scaleItems: [NSMenuItem] = []

    @objc func chooseScale(_ sender: NSMenuItem) {
        guard let s = Scale(rawValue: sender.tag) else { return }
        scale = s
        UserDefaults.standard.set(s.rawValue, forKey: "scaleMode")
        if window.styleMask.contains(.fullScreen) { window.toggleFullScreen(nil) }
        applyScale()
    }

    /// Resize the window to the chosen scale for the current source resolution, keeping it on screen.
    func applyScale() {
        dispatchPrecondition(condition: .onQueue(.main))
        for item in scaleItems { item.state = item.tag == scale.rawValue ? .on : .off }
        let w = CGFloat(card.width > 0 ? card.width : 1280), h = CGFloat(card.height > 0 ? card.height : 720)
        window.contentAspectRatio = NSSize(width: w, height: h)
        guard !window.styleMask.contains(.fullScreen), let screen = window.screen ?? NSScreen.main else { return }
        let visible = screen.visibleFrame
        let chrome = window.frame.height - window.contentLayoutRect.height       // title bar
        let maxW = visible.width, maxH = visible.height - chrome
        var size: NSSize
        switch scale {
        case .actualPixels: size = NSSize(width: w / screen.backingScaleFactor, height: h / screen.backingScaleFactor)
        case .points100:    size = NSSize(width: w, height: h)
        case .points200:    size = NSSize(width: w * 2, height: h * 2)
        case .fit:          size = NSSize(width: maxW, height: maxH)
        }
        let k = min(1, maxW / size.width, maxH / size.height, scale == .fit ? .infinity : 1)
        let fitK = scale == .fit ? min(maxW / w, maxH / h) : k
        size = scale == .fit ? NSSize(width: w * fitK, height: h * fitK) : NSSize(width: size.width * k, height: size.height * k)
        if k < 1 && scale != .fit { log("window: requested size does not fit the screen, scaled to \(Int(k * 100))%") }
        var frame = window.frameRect(forContentRect: NSRect(origin: .zero, size: size))
        let old = window.frame
        frame.origin = NSPoint(x: old.midX - frame.width / 2, y: old.maxY - frame.height)   // keep the title bar where it was
        frame.origin.x = min(max(frame.origin.x, visible.minX), visible.maxX - frame.width)
        frame.origin.y = min(max(frame.origin.y, visible.minY), visible.maxY - frame.height)
        window.setFrame(frame, display: true, animate: true)
    }

    func buildMenus() {
        let main = NSMenu()
        let appItem = NSMenuItem(); main.addItem(appItem)
        let appMenu = NSMenu()
        appMenu.addItem(withTitle: "Quit HD60 Player", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appItem.submenu = appMenu

        let viewItem = NSMenuItem(); main.addItem(viewItem)
        let view = NSMenu(title: "View")
        let entries: [(String, String, Scale)] = [("Actual Pixels (1:1)", "0", .actualPixels), ("100% (Points)", "1", .points100),
                                                  ("200%", "2", .points200), ("Fit to Screen", "3", .fit)]
        for (title, key, sc) in entries {
            let item = NSMenuItem(title: title, action: #selector(chooseScale(_:)), keyEquivalent: key)
            item.target = self; item.tag = sc.rawValue
            view.addItem(item); scaleItems.append(item)
        }
        view.addItem(.separator())
        let fs = NSMenuItem(title: "Enter Full Screen", action: #selector(NSWindow.toggleFullScreen(_:)), keyEquivalent: "f")
        fs.keyEquivalentModifierMask = [.command, .control]
        view.addItem(fs)
        viewItem.submenu = view
        NSApp.mainMenu = main
    }

    func applicationDidFinishLaunching(_ n: Notification) {
        window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 1280, height: 720),
                          styleMask: [.titled, .closable, .miniaturizable, .resizable],
                          backing: .buffered, defer: false)
        window.title = "HD60 Pro"
        let view = VideoView(display)
        window.contentView = view
        overlay = NSTextField(labelWithString: "Starting (about 10 seconds)...")
        overlay.font = .systemFont(ofSize: 28, weight: .semibold)
        overlay.textColor = .white
        overlay.alignment = .center
        overlay.drawsBackground = true
        overlay.backgroundColor = NSColor.black.withAlphaComponent(0.6)
        overlay.translatesAutoresizingMaskIntoConstraints = false
        view.addSubview(overlay)
        NSLayoutConstraint.activate([overlay.centerXAnchor.constraint(equalTo: view.centerXAnchor),
                                     overlay.centerYAnchor.constraint(equalTo: view.centerYAnchor)])
        window.delegate = self
        NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] e in
            guard let self else { return e }
            switch e.keyCode {
            case 126: self.audio.gain = min(16, self.audio.gain * 1.25)            // up arrow
            case 125: self.audio.gain = max(0.25, self.audio.gain / 1.25)          // down arrow
            case 46:  self.audio.muted.toggle()                                    // m
            case 33, 30:                                                           // [ and ]: encoder quantizer (lower = finer, probably)
                let q = e.keyCode == 33 ? max(1, self.card.quality - 2) : min(51, self.card.quality + 2)
                self.card.quality = q
                self.setOverlay("Target quantizer \(q)")
                DispatchQueue.main.asyncAfter(deadline: .now() + 1.2) { if self.overlay.stringValue.contains("quantizer") { self.setOverlay(nil) } }
                return nil
            default: return e
            }
            let msg = self.audio.muted ? "Muted" : String(format: "Volume x%.1f", self.audio.gain)
            self.setOverlay(msg)
            DispatchQueue.main.asyncAfter(deadline: .now() + 1.2) { if self.overlay.stringValue.contains(msg) { self.setOverlay(nil) } }
            return nil
        }
        window.collectionBehavior = [.fullScreenPrimary]
        buildMenus()
        window.center()
        applyScale()
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        Thread.detachNewThread { self.run() }
    }

    func setTitle(_ s: String) { DispatchQueue.main.async { self.window.title = s } }
    func setOverlay(_ s: String?) {
        DispatchQueue.main.async {
            if let s { self.overlay.stringValue = "  " + s + "  "; self.overlay.isHidden = false } else { self.overlay.isHidden = true }
        }
    }

    func run() {
        if let e = card.open() { fail(e); return }
        _ = card.subscribe()
        while running {
            setOverlay("Starting capture (about 10 seconds)...")
            card.clearEvents()
            if let e = card.start() {
                log("start failed: " + e)
                setOverlay("Waiting for a supported source (progressive 480p-1080p)...")
                for _ in 0..<30 where running { usleep(100_000) }
                continue
            }
            DispatchQueue.main.async { self.applyScale() }       // new source resolution: resize to the chosen scale
            streamLoop()
            card.stop()
            display.reset()
        }
    }

    /// Runs until the stream needs restarting (or the app quits).
    func streamLoop() {
        let title = "HD60 Pro  \(card.width)x\(card.height)@\(card.fps)"
        setTitle(title)
        setOverlay(nil)
        log("streaming \(card.width)x\(card.height)@\(card.fps), events by \(card.irqMode ? "interrupt" : "polling")")

        var next = 0                       // card cycles its four slots in order
        var frames = 0, events = 0, bytes = 0, lastReport = Date()
        var lastFrame = Date(), restoredAt: Date? = nil, noSignal = false
        var audioEvents = 0
        var anext = 0
        var lateTails = 0, statsWindowStart = Date(), statsFrames = 0, statsBytes = 0
        // Adaptive quantizer: aim for card.quality (the user's setting) but coarsen fast when frames get huge
        // (e.g. the MiSTer menu's noise background), then drift back once the picture calms down.
        var qCur = card.quality, lastQChange = Date(), windowMaxLen = 0, oversize = 0
        func setQ(_ q: UInt64, _ why: String) {
            guard q != qCur else { return }
            qCur = q; lastQChange = Date()
            _ = card.call(5, input: [q])
            log("adaptive quantizer -> \(q) (\(why))")
        }
        let pool = card.pool!
        while running {
            let next_ev = card.waitEvent(ms: 100)
            // Video can stall while audio events keep arriving (e.g. after the source reboots), so check on every pass.
            let now = Date()
            if let r = restoredAt, now.timeIntervalSince(r) > 3, now.timeIntervalSince(lastFrame) > 3 {
                log("signal is back but no frames: restarting capture"); setOverlay("Restarting capture..."); return
            }
            if !noSignal, now.timeIntervalSince(lastFrame) > 8 {
                log("no frames for 8 s: restarting capture"); setOverlay("Restarting capture..."); return
            }
            guard let ev = next_ev else { continue }
            if ev[0] == 99 {   // the driver says the stream is not running (e.g. stopped by another client)
                log(String(format: "driver call failed (0x%llx): restarting capture", ev[1]))
                restarts += 1
                if restarts > 3 { fail(String(format: "the driver keeps failing (0x%llx); unplug/replug the card and retry", ev[1])); return }
                setOverlay("Restarting capture..."); return
            }
            if ev[0] == 3 { fail("lost the card (PCIe link down); unplug/replug and retry"); return }
            if ev[0] == 4 { noSignal = true; log("no signal"); setOverlay("No signal"); setTitle(title + "  no signal"); continue }
            if ev[0] == 5 { noSignal = false; restoredAt = Date(); log("signal restored"); setOverlay("Signal restored..."); continue }
            events += 1

            // Audio: EVENT bits 16..23 mean a 4096-byte slot was filled (channel 0). The token at BAR0+0x4c is
            // 0xA5A5A5A0 | the slot just filled; the card fills the slots in order. Play the unread slots up to and
            // including that one, oldest first. Without the token the reader waited on slot 0 and, when it landed,
            // played it ahead of the three older slots, so the sound jumped back and forth every 85 ms (a warble).
            if ev[2] & 0xff0000 != 0 {
                audioEvents += 1
                func unread(_ s: Int) -> Bool {
                    let w = (pool + card.audioBase + s * 0x2000).assumingMemoryBound(to: UInt64.self)
                    return !(w[0] == 0xA5A5A5A5A5A5A5A5 && w[1] == 0xA5A5A5A5A5A5A5A5)
                }
                let raw = ev.count > 6 ? UInt32(truncatingIfNeeded: ev[6]) : 0
                var count = 4
                if raw & ~3 == 0xA5A5A5A0 {
                    let tok = Int(raw & 3)
                    // Slots before the filled one with nothing new were already played: catch the reader up.
                    while unread(tok) && anext != tok && !unread(anext) { anext = (anext + 1) % 4 }
                    count = (tok - anext + 4) % 4 + 1
                }
                for _ in 0..<count where unread(anext) {
                    let slot = pool + card.audioBase + anext * 0x2000
                    audio.push(slot, bytes: 4096)
                    let w = slot.assumingMemoryBound(to: UInt64.self)
                    w[0] = 0xA5A5A5A5A5A5A5A5; w[1] = 0xA5A5A5A5A5A5A5A5                  // consumed
                    anext = (anext + 1) % 4
                }
            }

            // Consume every complete access unit waiting in the ring, in slot order.
            for _ in 0..<4 {
                let base = pool + card.h264Base + next * card.h264Stride
                let hdr = base.assumingMemoryBound(to: UInt32.self)
                let len = Int(hdr[0]), slotId = Int(hdr[3]), copy = Int(hdr[4])
                let payload = (base + 4096).assumingMemoryBound(to: UInt8.self)
                guard len > 0, len == copy, slotId == next + 1,
                      (payload[0] == 0 && payload[1] == 0 && (payload[2] == 1 || (payload[2] == 0 && payload[3] == 1)))
                else { break }
                windowMaxLen = max(windowMaxLen, len)
                if len > 700_000 && Date().timeIntervalSince(lastQChange) > 0.25 {
                    setQ(min(51, qCur + 6), "frame of \(len / 1024) KB")
                }
                if len > card.h264Stride - 4096 - 65536 {
                    // At or near the slot's 1 MiB capacity the frame is probably truncated: drop it and resync on a keyframe.
                    hdr[0] = 0; hdr[3] = 0; hdr[4] = 0
                    oversize += 1
                    display.waitForKeyframe()
                    next = (next + 1) % 4
                    continue
                }
                // The header can be visible before the whole bitstream has landed. We wipe each slot's payload after
                // reading it, so a frame is complete only when its middle and tail are no longer wipe-pattern.
                func landed() -> Bool {
                    func isWipe(_ off: Int) -> Bool {
                        let q = UnsafeRawPointer(payload + off)
                        return q.load(as: UInt64.self) == 0xA5A5A5A5A5A5A5A5 && q.load(fromByteOffset: 8, as: UInt64.self) == 0xA5A5A5A5A5A5A5A5
                    }
                    return len < 64 || (!isWipe(len - 16) && !isWipe(len / 2))
                }
                var waited = 0
                while !landed() && waited < 40 { usleep(250); waited += 1 }   // up to 10 ms
                if waited > 0 { lateTails += 1 }
                var data = Data(bytes: payload, count: len)           // copy out first
                var tries = 0                                         // then confirm the slot did not change under us
                while data.withUnsafeBytes({ memcmp($0.baseAddress!, payload, len) }) != 0 && tries < 4 {
                    usleep(500); data = Data(bytes: payload, count: len); tries += 1
                }
                if Int(hdr[0]) != len { break }                       // overwritten while copying: skip
                hdr[0] = 0; hdr[3] = 0; hdr[4] = 0                    // mark consumed
                memset(payload, 0xA5, min(len + 64, card.slotSize - 4096))   // wipe so stale bytes cannot pass as a landed frame
                data.withUnsafeBytes { display.submit($0.bindMemory(to: UInt8.self)) }
                frames += 1; bytes += len
                lastFrame = Date()
                if noSignal || restoredAt != nil { noSignal = false; restoredAt = nil; setOverlay(nil) }
                next = (next + 1) % 4
            }
            if Date().timeIntervalSince(lastReport) >= 1 {
                if qCur > card.quality && windowMaxLen < 250_000 && Date().timeIntervalSince(lastQChange) > 2 {
                    setQ(max(card.quality, qCur - 2), "frames calm, max \(windowMaxLen / 1024) KB")
                } else if qCur < card.quality {
                    setQ(card.quality, "user setting")
                }
                windowMaxLen = 0
                let dt = Date().timeIntervalSince(lastReport)
                if !noSignal { setTitle(title + String(format: "  %.0f fps  q%llu", Double(frames) / dt, qCur)) }
                statsFrames += frames; statsBytes += bytes
                if Date().timeIntervalSince(statsWindowStart) >= 10 {
                    let sw = Date().timeIntervalSince(statsWindowStart)
                    log(String(format: "%.1f fps, %.1f Mbit/s, quantizer %llu, audio peak %.2f, late frame tails %d, oversize frames %d, audio drops %d",
                               Double(statsFrames) / sw, Double(statsBytes) * 8 / sw / 1e6, qCur, audio.takePeak(), lateTails, oversize, audio.dropped))
                    statsFrames = 0; statsBytes = 0; statsWindowStart = Date()
                }
                frames = 0; events = 0; bytes = 0; lastReport = Date()
            }
        }
    }

    func fail(_ msg: String) {
        log("error: " + msg)
        DispatchQueue.main.async {
            let a = NSAlert(); a.messageText = "HD60 Pro"; a.informativeText = msg; a.runModal()
            NSApp.terminate(nil)
        }
    }

    func windowWillClose(_ n: Notification) { NSApp.terminate(nil) }

    func applicationWillTerminate(_ n: Notification) {
        running = false
        card.stop()
        log("stopped")
    }
}

let app = NSApplication.shared
app.setActivationPolicy(.regular)
let delegate = AppDelegate()
app.delegate = delegate
signal(SIGINT) { _ in exit(0) }
app.run()
