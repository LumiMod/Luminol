import Foundation
import CoreLocation

/// Adaptive low-power GPS service tightly coupled to BLE connection lifecycle:
///   - Completely STOPPED (0% GPS drain) while camera is disconnected / powered off.
///   - Started automatically on BLE connect (including iOS background restore wakes).
///   - Filters noisy/stale fixes, throttles movement pushes, and avoids redundant writes
///     while stationary (camera retains its EXIF GPS buffer; keepalive refreshes it before 180 s).
final class LocationSyncService: NSObject, CLLocationManagerDelegate {
    private let manager = CLLocationManager()

    var onAuthorizationChange: ((CLAuthorizationStatus) -> Void)?
    var onLocationUpdate: ((CLLocation) -> Void)?
    var onError: ((Error) -> Void)?

    private(set) var isRunning = false
    private(set) var lastValidLocation: CLLocation?
    private var currentMode: SyncPowerMode = .balanced

    override init() {
        super.init()
        manager.delegate = self
        manager.activityType = .other
        manager.pausesLocationUpdatesAutomatically = false
        manager.showsBackgroundLocationIndicator = true
        applyMode(.balanced)
    }

    var authorizationStatus: CLAuthorizationStatus {
        manager.authorizationStatus
    }

    func requestAlwaysPermission() {
        let st = manager.authorizationStatus
        if st == .notDetermined {
            manager.requestWhenInUseAuthorization()
        } else if st == .authorizedWhenInUse {
            manager.requestAlwaysAuthorization()
        }
    }

    func applyMode(_ mode: SyncPowerMode) {
        currentMode = mode
        manager.desiredAccuracy = mode.desiredAccuracy
        manager.distanceFilter = mode.distanceFilterMeters
    }

    func start() {
        let st = manager.authorizationStatus
        guard st == .authorizedAlways || st == .authorizedWhenInUse else {
            return
        }
        manager.allowsBackgroundLocationUpdates = true
        applyMode(currentMode)
        guard !isRunning else { return }
        isRunning = true
        manager.startUpdatingLocation()
    }

    func stop() {
        guard isRunning else { return }
        isRunning = false
        manager.stopUpdatingLocation()
    }

    /// Trigger a single one-shot refresh (used when camera sends NEED_FIX while stationary).
    func requestImmediateFix() {
        let st = manager.authorizationStatus
        guard st == .authorizedAlways || st == .authorizedWhenInUse else { return }
        manager.requestLocation()
    }

    // MARK: - CLLocationManagerDelegate

    func locationManagerDidChangeAuthorization(_ manager: CLLocationManager) {
        let st = manager.authorizationStatus
        if st == .authorizedAlways {
            manager.allowsBackgroundLocationUpdates = true
        } else if st == .authorizedWhenInUse {
            // Escalate seamlessly to Always so locked-screen BLE reconnect can start GPS.
            manager.requestAlwaysAuthorization()
        }
        onAuthorizationChange?(st)
    }

    func locationManager(_ manager: CLLocationManager, didUpdateLocations locations: [CLLocation]) {
        // Pick the newest location that passes accuracy and freshness filters.
        for loc in locations.reversed() {
            guard loc.horizontalAccuracy >= 0, loc.horizontalAccuracy <= 65 else { continue }
            guard abs(loc.timestamp.timeIntervalSinceNow) <= 30 else { continue }
            guard !(loc.coordinate.latitude == 0 && loc.coordinate.longitude == 0) else { continue }
            lastValidLocation = loc
            onLocationUpdate?(loc)
            break
        }
    }

    func locationManager(_ manager: CLLocationManager, didFailWithError error: Error) {
        // CLError.locationUnknown is transient during GPS warm-up; ignore silently.
        if let clErr = error as? CLError, clErr.code == .locationUnknown {
            return
        }
        onError?(error)
    }
}
