import Foundation
import CoreLocation

enum SyncPowerMode: String, CaseIterable, Identifiable {
    case eco
    case balanced
    case track

    var id: String { rawValue }

    var title: String {
        switch self {
        case .eco:      return "Eco"
        case .balanced: return "Balanced"
        case .track:    return "High Freq"
        }
    }

    var subtitle: String {
        switch self {
        case .eco:      return "25 m · ≥10 s · 10 m acc"
        case .balanced: return "10 m · ≥5 s · 10 m acc"
        case .track:    return "5 m · ≥3 s · Best GPS"
        }
    }

    var distanceFilterMeters: CLLocationDistance {
        switch self {
        case .eco:      return 25
        case .balanced: return 10
        case .track:    return 5
        }
    }

    var desiredAccuracy: CLLocationAccuracy {
        switch self {
        case .eco:      return kCLLocationAccuracyNearestTenMeters
        case .balanced: return kCLLocationAccuracyNearestTenMeters
        case .track:    return kCLLocationAccuracyBest
        }
    }

    /// Minimum spacing between movement-driven BLE GPS writes (seconds).
    var minPushInterval: TimeInterval {
        switch self {
        case .eco:      return 10
        case .balanced: return 5
        case .track:    return 3
        }
    }

    /// Stationary heartbeat interval to prevent the camera's 180 s stale expiry.
    var keepaliveInterval: TimeInterval {
        switch self {
        case .eco:      return 120
        case .balanced: return 90
        case .track:    return 60
        }
    }
}

enum ConnectionPhase: Equatable {
    case bluetoothUnavailable(String)
    case unpaired
    case scanning
    case waitingForCamera
    case connecting
    case discovering
    case connected

    var label: String {
        switch self {
        case .bluetoothUnavailable(let reason): return reason
        case .unpaired:         return "Not Paired"
        case .scanning:         return "Scanning..."
        case .waitingForCamera: return "Waiting for Camera"
        case .connecting:       return "Connecting..."
        case .discovering:      return "Syncing Services..."
        case .connected:        return "Connected"
        }
    }

    var isConnected: Bool { self == .connected }
}

struct DiscoveredCamera: Identifiable, Equatable {
    let id: UUID
    let name: String
    var rssi: Int
    var lastSeen: Date
}

struct SyncLogEntry: Identifiable {
    let id = UUID()
    let timestamp: Date
    let message: String
}
