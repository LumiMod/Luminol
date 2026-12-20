import SwiftUI
import UIKit

/// Ensures `BLEGeotagManager.shared` (and its `CBCentralManager` restore identifier)
/// is instantiated immediately when iOS relaunches the app in the background via
/// CoreBluetooth State Preservation & Restoration before any UI scene attaches.
final class LuminolAppDelegate: NSObject, UIApplicationDelegate {
    func application(
        _ application: UIApplication,
        didFinishLaunchingWithOptions launchOptions: [UIApplication.LaunchOptionsKey: Any]? = nil
    ) -> Bool {
        _ = BLEGeotagManager.shared
        return true
    }
}

@main
struct LuminolApp: App {
    @UIApplicationDelegateAdaptor(LuminolAppDelegate.self) private var appDelegate
    @StateObject private var manager = BLEGeotagManager.shared

    var body: some Scene {
        WindowGroup {
            ContentView()
                .environmentObject(manager)
                .preferredColorScheme(.dark)
        }
    }
}
