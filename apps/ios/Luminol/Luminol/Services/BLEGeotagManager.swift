import Foundation
import CoreBluetooth
import CoreLocation
import Combine
import UIKit

/// Central BLE + GPS orchestrator for Luminol DC-S5 `geotag.s5p`.
///
/// Key iOS background reliability guarantees:
/// 1. `CBCentralManagerOptionRestoreIdentifierKey` enables CoreBluetooth State Preservation
///    and Restoration so `bluetoothd` wakes or relaunches this app when the camera boots.
/// 2. Pending `central.connect(peripheral, options: nil)` without active scanning lets iOS
///    hardware wait indefinitely at near-zero power for the DC-S5's fixed Public BD_ADDR.
/// 3. GPS is strictly gated on an active BLE connection: 0% GPS battery drain while camera is OFF.
/// 4. Stationary keepalive + camera `NEED_FIX` notifications prevent the 180 s EXIF expiry
///    without spamming the radio while standing still.
final class BLEGeotagManager: NSObject, ObservableObject {
    static let shared = BLEGeotagManager()

    private static let restoreIdentifier = "com.lumimod.luminol.geotag.central"
    private static let kSavedCameraID    = "luminol.geo.cameraUUID"
    private static let kSavedCameraName  = "luminol.geo.cameraName"
    private static let kPowerMode        = "luminol.geo.powerMode"
    private static let kAutoClockSync    = "luminol.geo.autoClockSync"
    private static let kAutoReconnect    = "luminol.geo.autoReconnect"

    // MARK: - Published UI State

    @Published private(set) var phase: ConnectionPhase = .unpaired
    @Published private(set) var bluetoothState: CBManagerState = .unknown
    @Published private(set) var locationAuth: CLAuthorizationStatus = .notDetermined
    @Published private(set) var discoveredCameras: [DiscoveredCamera] = []

    @Published private(set) var savedCameraID: UUID?
    @Published private(set) var savedCameraName: String?

    @Published var powerMode: SyncPowerMode {
        didSet {
            UserDefaults.standard.set(powerMode.rawValue, forKey: Self.kPowerMode)
            locationService.applyMode(powerMode)
            let m = powerMode
            bleQueue.async { [weak self] in self?.blePowerMode = m }
            appendLog("Power mode -> \(powerMode.title) (\(powerMode.subtitle))")
        }
    }

    @Published var autoClockSync: Bool {
        didSet {
            UserDefaults.standard.set(autoClockSync, forKey: Self.kAutoClockSync)
            let v = autoClockSync
            bleQueue.async { [weak self] in self?.bleAutoClockSync = v }
        }
    }

    @Published var autoReconnect: Bool {
        didSet {
            UserDefaults.standard.set(autoReconnect, forKey: Self.kAutoReconnect)
            let v = autoReconnect
            bleQueue.async { [weak self] in
                guard let self else { return }
                self.bleAutoReconnect = v
                if v {
                    self.armPendingReconnect()
                } else if let p = self.activePeripheral, p.state != .connected {
                    self.centralManager.cancelPeripheralConnection(p)
                    DispatchQueue.main.async { self.phase = .unpaired }
                }
            }
        }
    }

    @Published private(set) var cameraStatus: GeotagProtocol.CameraStatus?
    @Published private(set) var lastLocation: CLLocation?
    @Published private(set) var lastFixSentAt: Date?
    @Published private(set) var lastClockSentAt: Date?
    @Published private(set) var totalFixesSent: Int = 0
    @Published private(set) var totalClocksSent: Int = 0
    @Published private(set) var logs: [SyncLogEntry] = []

    // MARK: - Private BLE / Location State

    private let bleQueue = DispatchQueue(label: "com.lumimod.luminol.ble", qos: .utility)
    private var centralManager: CBCentralManager!
    private let locationService = LocationSyncService()

    private var activePeripheral: CBPeripheral?
    private var discoveredPeripherals: [UUID: CBPeripheral] = [:]
    private var gpsFixChar: CBCharacteristic?
    private var timeSyncChar: CBCharacteristic?
    private var camStatusChar: CBCharacteristic?

    private var latestLocation: CLLocation?
    private var blePowerMode: SyncPowerMode = .balanced
    private var bleAutoClockSync: Bool = true
    private var bleAutoReconnect: Bool = true
    private var bleSavedCameraID: UUID?
    private var bleSavedCameraName: String?

    private var lastSentLocation: CLLocation?
    private var lastSentDate: Date?
    private var lastClockSyncDate: Date?
    private var keepaliveTimer: DispatchSourceTimer?
    private var tzObserver: NSObjectProtocol?

    private override init() {
        let ud = UserDefaults.standard
        if let rawMode = ud.string(forKey: Self.kPowerMode),
           let parsed = SyncPowerMode(rawValue: rawMode) {
            self.powerMode = parsed
            self.blePowerMode = parsed
        } else {
            self.powerMode = .balanced
            self.blePowerMode = .balanced
        }
        let clk = ud.object(forKey: Self.kAutoClockSync) as? Bool ?? true
        let reconn = ud.object(forKey: Self.kAutoReconnect) as? Bool ?? true
        self.autoClockSync = clk
        self.autoReconnect = reconn
        self.bleAutoClockSync = clk
        self.bleAutoReconnect = reconn

        if let idStr = ud.string(forKey: Self.kSavedCameraID), let uuid = UUID(uuidString: idStr) {
            let nm = ud.string(forKey: Self.kSavedCameraName) ?? "Luminol-S5"
            self.savedCameraID = uuid
            self.savedCameraName = nm
            self.bleSavedCameraID = uuid
            self.bleSavedCameraName = nm
        }

        super.init()

        locationService.applyMode(powerMode)
        locationAuth = locationService.authorizationStatus

        locationService.onAuthorizationChange = { [weak self] status in
            DispatchQueue.main.async {
                guard let self else { return }
                self.locationAuth = status
                if self.phase.isConnected && (status == .authorizedAlways || status == .authorizedWhenInUse) {
                    self.locationService.start()
                }
            }
        }
        locationService.onLocationUpdate = { [weak self] loc in
            self?.handleNewLocation(loc)
        }
        locationService.onError = { [weak self] err in
            self?.appendLog("GPS error: \(err.localizedDescription)")
        }

        tzObserver = NotificationCenter.default.addObserver(
            forName: NSNotification.Name.NSSystemTimeZoneDidChange,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            guard let self, self.phase.isConnected, self.autoClockSync else { return }
            self.appendLog("Timezone changed -> syncing camera clock")
            self.bleQueue.async { self.sendTimeSync(force: true) }
        }

        centralManager = CBCentralManager(
            delegate: self,
            queue: bleQueue,
            options: [
                CBCentralManagerOptionRestoreIdentifierKey: Self.restoreIdentifier,
                CBCentralManagerOptionShowPowerAlertKey: true
            ]
        )
    }

    deinit {
        if let tzObserver { NotificationCenter.default.removeObserver(tzObserver) }
        stopKeepaliveTimer()
    }

    // MARK: - Public Actions

    func requestLocationPermission() {
        locationService.requestAlwaysPermission()
    }

    func startScan() {
        bleQueue.async { [weak self] in
            guard let self else { return }
            guard self.centralManager.state == .poweredOn else { return }
            DispatchQueue.main.async {
                self.discoveredCameras.removeAll()
                self.phase = .scanning
            }
            self.discoveredPeripherals.removeAll()
            self.centralManager.scanForPeripherals(
                withServices: [GeotagProtocol.serviceUUID],
                options: [CBCentralManagerScanOptionAllowDuplicatesKey: false]
            )
            self.appendLog("Scanning for Luminol BLE Geotag cameras...")
        }
    }

    func stopScan() {
        bleQueue.async { [weak self] in
            guard let self else { return }
            self.centralManager.stopScan()
            DispatchQueue.main.async {
                if self.phase == .scanning {
                    self.phase = (self.savedCameraID != nil) ? .waitingForCamera : .unpaired
                }
            }
        }
    }

    func selectAndConnect(cameraID: UUID) {
        bleQueue.async { [weak self] in
            guard let self else { return }
            self.centralManager.stopScan()
            guard let peripheral = self.discoveredPeripherals[cameraID]
                    ?? self.centralManager.retrievePeripherals(withIdentifiers: [cameraID]).first else {
                self.appendLog("Camera not found in CoreBluetooth cache")
                return
            }
            let name = peripheral.name ?? self.discoveredCameras.first(where: { $0.id == cameraID })?.name ?? "Luminol-S5"
            self.persistCamera(id: peripheral.identifier, name: name)
            self.connectPeripheral(peripheral)
        }
    }

    func reconnectSavedCamera() {
        bleQueue.async { [weak self] in
            self?.armPendingReconnect()
        }
    }

    func forgetCamera() {
        bleQueue.async { [weak self] in
            guard let self else { return }
            self.centralManager.stopScan()
            if let p = self.activePeripheral {
                self.centralManager.cancelPeripheralConnection(p)
            }
            self.activePeripheral = nil
            self.gpsFixChar = nil
            self.timeSyncChar = nil
            self.camStatusChar = nil
            self.bleSavedCameraID = nil
            self.bleSavedCameraName = nil
            self.stopKeepaliveTimer()
            DispatchQueue.main.async {
                self.locationService.stop()
                self.savedCameraID = nil
                self.savedCameraName = nil
                self.cameraStatus = nil
                self.phase = .unpaired
                UserDefaults.standard.removeObject(forKey: Self.kSavedCameraID)
                UserDefaults.standard.removeObject(forKey: Self.kSavedCameraName)
            }
            self.appendLog("Forgot saved camera")
        }
    }

    func syncNow() {
        bleQueue.async { [weak self] in
            guard let self else { return }
            if self.bleAutoClockSync {
                self.sendTimeSync(force: true)
            }
            if let loc = self.latestLocation,
               abs(loc.timestamp.timeIntervalSinceNow) <= 60 {
                self.sendGPSFix(loc, reason: "manual")
            } else {
                DispatchQueue.main.async {
                    self.locationService.requestImmediateFix()
                }
                self.appendLog("Requested fresh GPS fix...")
            }
            if let p = self.activePeripheral, let stChar = self.camStatusChar {
                p.readValue(for: stChar)
            }
        }
    }

    func clearCameraFix() {
        bleQueue.async { [weak self] in
            guard let self, let p = self.activePeripheral, let ch = self.gpsFixChar else { return }
            let pkt = GeotagProtocol.encodeGPSClear()
            let writeType: CBCharacteristicWriteType = ch.properties.contains(.writeWithoutResponse)
                ? .withoutResponse : .withResponse
            p.writeValue(pkt, for: ch, type: writeType)
            self.appendLog("Sent clear-fix ('V') to camera")
            if let stChar = self.camStatusChar {
                p.readValue(for: stChar)
            }
        }
    }

    // MARK: - Internal Connection & Adaptive Sync Logic

    private func persistCamera(id: UUID, name: String) {
        bleSavedCameraID = id
        bleSavedCameraName = name
        UserDefaults.standard.set(id.uuidString, forKey: Self.kSavedCameraID)
        UserDefaults.standard.set(name, forKey: Self.kSavedCameraName)
        DispatchQueue.main.async {
            self.savedCameraID = id
            self.savedCameraName = name
        }
    }

    private func armPendingReconnect() {
        guard centralManager.state == .poweredOn else { return }
        guard bleAutoReconnect, let savedID = bleSavedCameraID else {
            DispatchQueue.main.async {
                if !self.phase.isConnected && self.phase != .scanning {
                    self.phase = .unpaired
                }
            }
            return
        }
        if let p = activePeripheral, (p.state == .connected || p.state == .connecting) {
            if p.state == .connecting {
                DispatchQueue.main.async { self.phase = .waitingForCamera }
            }
            return
        }

        if let peripheral = centralManager.retrievePeripherals(withIdentifiers: [savedID]).first {
            activePeripheral = peripheral
            peripheral.delegate = self
            DispatchQueue.main.async { self.phase = .waitingForCamera }
            // Pending zero-scan connect: bluetoothd waits indefinitely at ultra-low power
            // and wakes/relaunches the app in background the moment DC-S5 powers on.
            centralManager.connect(peripheral, options: nil)
            appendLog("Pending background auto-reconnect armed for \(bleSavedCameraName ?? savedID.uuidString)")
        } else {
            DispatchQueue.main.async { self.phase = .waitingForCamera }
        }
    }

    private func connectPeripheral(_ peripheral: CBPeripheral) {
        activePeripheral = peripheral
        peripheral.delegate = self
        DispatchQueue.main.async { self.phase = .connecting }
        centralManager.connect(peripheral, options: nil)
        appendLog("Connecting to \(peripheral.name ?? peripheral.identifier.uuidString)...")
    }

    private func handleNewLocation(_ loc: CLLocation) {
        DispatchQueue.main.async { self.lastLocation = loc }
        bleQueue.async { [weak self] in
            guard let self else { return }
            self.latestLocation = loc
            guard let p = self.activePeripheral, p.state == .connected, self.gpsFixChar != nil else {
                return
            }
            let now = Date()
            let mode = self.blePowerMode

            if let prevDate = self.lastSentDate, let prevLoc = self.lastSentLocation {
                let dt = now.timeIntervalSince(prevDate)
                let dist = loc.distance(from: prevLoc)
                let improvedAcc = (loc.horizontalAccuracy + 8.0) < prevLoc.horizontalAccuracy

                // Throttle rapid movement updates, skip redundant stationary updates until keepalive.
                if dt < mode.minPushInterval && !improvedAcc {
                    return
                }
                if dist < mode.distanceFilterMeters && dt < mode.keepaliveInterval && !improvedAcc {
                    return
                }
            }
            self.sendGPSFix(loc, reason: "move")
        }
    }

    private func sendGPSFix(_ loc: CLLocation, reason: String) {
        guard let p = activePeripheral, p.state == .connected, let ch = gpsFixChar else { return }
        // Use current timestamp for stationary keepalive so the camera resets its 180 s stale timer
        // while keeping the exact coordinate.
        let fixTime = (reason == "keepalive" || reason == "need_fix") ? Date() : loc.timestamp
        guard let pkt = GeotagProtocol.encodeGPSFix(
            latitude: loc.coordinate.latitude,
            longitude: loc.coordinate.longitude,
            altitudeMeters: loc.altitude,
            timestamp: fixTime
        ) else { return }

        let writeType: CBCharacteristicWriteType = ch.properties.contains(.writeWithoutResponse)
            ? .withoutResponse : .withResponse
        p.writeValue(pkt, for: ch, type: writeType)

        lastSentLocation = loc
        lastSentDate = Date()
        DispatchQueue.main.async {
            self.lastFixSentAt = self.lastSentDate
            self.totalFixesSent += 1
        }
        let latStr = String(format: "%.4f", loc.coordinate.latitude)
        let lonStr = String(format: "%.4f", loc.coordinate.longitude)
        appendLog("TX GPS (\(reason)): \(latStr), \(lonStr) ±\(Int(loc.horizontalAccuracy))m")
    }

    private func sendTimeSync(force: Bool) {
        guard bleAutoClockSync else { return }
        guard let p = activePeripheral, p.state == .connected, let ch = timeSyncChar else { return }
        let now = Date()
        if !force, let last = lastClockSyncDate, now.timeIntervalSince(last) < 3600 {
            return
        }
        guard let pkt = GeotagProtocol.encodeTimeSync(date: now, timeZone: .current) else { return }
        let writeType: CBCharacteristicWriteType = ch.properties.contains(.write)
            ? .withResponse : .withoutResponse
        p.writeValue(pkt, for: ch, type: writeType)
        lastClockSyncDate = now
        DispatchQueue.main.async {
            self.lastClockSentAt = now
            self.totalClocksSent += 1
        }
        let tzHours = Double(TimeZone.current.secondsFromGMT(for: now)) / 3600.0
        appendLog(String(format: "TX Time: UTC%+.1f (DST=%d)", tzHours, TimeZone.current.isDaylightSavingTime(for: now) ? 1 : 0))
    }

    private func startKeepaliveTimer() {
        stopKeepaliveTimer()
        let timer = DispatchSource.makeTimerSource(queue: bleQueue)
        timer.schedule(deadline: .now() + 30, repeating: 30, leeway: .seconds(5))
        timer.setEventHandler { [weak self] in
            guard let self else { return }
            guard let p = self.activePeripheral, p.state == .connected, self.gpsFixChar != nil else {
                return
            }
            let now = Date()
            if let last = self.lastSentDate, now.timeIntervalSince(last) < self.blePowerMode.keepaliveInterval {
                return
            }
            if let loc = self.latestLocation {
                self.sendGPSFix(loc, reason: "keepalive")
            }
            if self.bleAutoClockSync, let lastClk = self.lastClockSyncDate, now.timeIntervalSince(lastClk) >= 4 * 3600 {
                self.sendTimeSync(force: true)
            }
        }
        timer.resume()
        keepaliveTimer = timer
    }

    private func stopKeepaliveTimer() {
        keepaliveTimer?.cancel()
        keepaliveTimer = nil
    }

    private func onServicesReady() {
        DispatchQueue.main.async {
            self.phase = .connected
            self.locationService.start()
        }
        startKeepaliveTimer()

        // 1. Immediately sync RTC/Timezone on connect (once per connection).
        sendTimeSync(force: true)

        // 2. If iPhone already has a fresh cached fix (< 60 s), send immediately so the first
        //    shot right after camera boot gets tagged without waiting for GPS cold lock.
        if let cached = latestLocation,
           abs(cached.timestamp.timeIntervalSinceNow) <= 60 {
            sendGPSFix(cached, reason: "cached")
        }
    }

    private func appendLog(_ msg: String) {
        DispatchQueue.main.async {
            self.logs.insert(SyncLogEntry(timestamp: Date(), message: msg), at: 0)
            if self.logs.count > 80 {
                self.logs.removeLast(self.logs.count - 80)
            }
        }
    }
}

// MARK: - CBCentralManagerDelegate

extension BLEGeotagManager: CBCentralManagerDelegate {
    func centralManager(_ central: CBCentralManager, willRestoreState dict: [String: Any]) {
        if let peripherals = dict[CBCentralManagerRestoredStatePeripheralsKey] as? [CBPeripheral],
           let first = peripherals.first {
            activePeripheral = first
            first.delegate = self
            appendLog("Restored BLE peripheral in background: \(first.name ?? first.identifier.uuidString)")
            if first.state == .connected {
                first.discoverServices([GeotagProtocol.serviceUUID])
            }
        }
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        DispatchQueue.main.async {
            self.bluetoothState = central.state
        }
        switch central.state {
        case .poweredOn:
            appendLog("Bluetooth ON")
            if let p = activePeripheral, p.state == .connected {
                p.discoverServices([GeotagProtocol.serviceUUID])
            } else {
                armPendingReconnect()
            }
        case .poweredOff:
            stopKeepaliveTimer()
            DispatchQueue.main.async {
                self.locationService.stop()
                self.phase = .bluetoothUnavailable("Bluetooth is Off")
            }
        case .unauthorized:
            DispatchQueue.main.async {
                self.phase = .bluetoothUnavailable("Bluetooth Permission Denied")
            }
        case .unsupported:
            DispatchQueue.main.async {
                self.phase = .bluetoothUnavailable("BLE Unsupported")
            }
        default:
            break
        }
    }

    func centralManager(
        _ central: CBCentralManager,
        didDiscover peripheral: CBPeripheral,
        advertisementData: [String: Any],
        rssi RSSI: NSNumber
    ) {
        let localName = (advertisementData[CBAdvertisementDataLocalNameKey] as? String)
            ?? peripheral.name
            ?? "Luminol-S5"
        discoveredPeripherals[peripheral.identifier] = peripheral
        let item = DiscoveredCamera(
            id: peripheral.identifier,
            name: localName,
            rssi: RSSI.intValue,
            lastSeen: Date()
        )
        DispatchQueue.main.async {
            if let idx = self.discoveredCameras.firstIndex(where: { $0.id == item.id }) {
                self.discoveredCameras[idx] = item
            } else {
                self.discoveredCameras.append(item)
            }
            self.discoveredCameras.sort { $0.rssi > $1.rssi }
        }
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        activePeripheral = peripheral
        peripheral.delegate = self
        gpsFixChar = nil
        timeSyncChar = nil
        camStatusChar = nil
        lastSentDate = nil
        lastClockSyncDate = nil
        if let name = peripheral.name, !name.isEmpty {
            persistCamera(id: peripheral.identifier, name: name)
        }
        DispatchQueue.main.async { self.phase = .discovering }
        appendLog("Connected to \(peripheral.name ?? "Luminol-S5"); discovering GATT...")
        peripheral.discoverServices([GeotagProtocol.serviceUUID])
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        appendLog("Connect failed: \(error?.localizedDescription ?? "unknown")")
        armPendingReconnect()
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        gpsFixChar = nil
        timeSyncChar = nil
        camStatusChar = nil
        stopKeepaliveTimer()
        let shouldReconn = bleAutoReconnect
        DispatchQueue.main.async {
            // Immediately power off iPhone GPS when camera turns off / disconnects -> 0% GPS drain!
            self.locationService.stop()
            self.cameraStatus = nil
            self.phase = shouldReconn ? .waitingForCamera : .unpaired
        }
        appendLog("Camera disconnected -> GPS stopped")
        armPendingReconnect()
    }
}

// MARK: - CBPeripheralDelegate

extension BLEGeotagManager: CBPeripheralDelegate {
    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        if let error {
            appendLog("Service discovery error: \(error.localizedDescription)")
            return
        }
        guard let svc = peripheral.services?.first(where: { $0.uuid == GeotagProtocol.serviceUUID }) else {
            appendLog("Luminol Geotag service not found on peripheral")
            return
        }
        peripheral.discoverCharacteristics(
            [GeotagProtocol.gpsFixCharUUID, GeotagProtocol.timeSyncCharUUID, GeotagProtocol.camStatusCharUUID],
            for: svc
        )
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        if let error {
            appendLog("Char discovery error: \(error.localizedDescription)")
            return
        }
        for ch in service.characteristics ?? [] {
            switch ch.uuid {
            case GeotagProtocol.gpsFixCharUUID:
                gpsFixChar = ch
            case GeotagProtocol.timeSyncCharUUID:
                timeSyncChar = ch
            case GeotagProtocol.camStatusCharUUID:
                camStatusChar = ch
                if ch.properties.contains(.notify) {
                    peripheral.setNotifyValue(true, for: ch)
                }
                if ch.properties.contains(.read) {
                    peripheral.readValue(for: ch)
                }
            default:
                break
            }
        }
        if gpsFixChar != nil && timeSyncChar != nil {
            onServicesReady()
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        guard error == nil, characteristic.uuid == GeotagProtocol.camStatusCharUUID,
              let data = characteristic.value,
              let status = GeotagProtocol.decodeCameraStatus(data) else { return }

        DispatchQueue.main.async {
            self.cameraStatus = status
        }

        // Handle camera demand-pull notifications (works even when app was suspended in background!)
        switch status.command {
        case .needFix:
            appendLog("Camera requested NEED_FIX (background wake)")
            if let loc = latestLocation,
               abs(loc.timestamp.timeIntervalSinceNow) <= 30 {
                sendGPSFix(loc, reason: "need_fix")
            } else {
                DispatchQueue.main.async { self.locationService.requestImmediateFix() }
            }
        case .needTime:
            appendLog("Camera requested NEED_TIME")
            sendTimeSync(force: true)
        case .timeAck:
            appendLog("Camera ACKed clock sync (#\(status.clkSyncCount))")
        case .info:
            break
        }
    }
}
