# Luminol Companion Apps

Multi-platform companion applications for **Luminol** on Panasonic LUMIX DC-S5 (`MC801` V2.90).

## Platforms

| Platform | Path | Target Plugin | Description |
| :--- | :--- | :--- | :--- |
| **iOS (SwiftUI)** | [`ios/Luminol/`](ios/Luminol/) | `geotag.s5p` | Ultra-low-power background BLE geotagging & automatic clock/timezone sync via CoreBluetooth State Preservation + CoreLocation. |

## Quick Start (iOS on macOS)

1. Open `apps/ios/Luminol/Luminol.xcodeproj` in Xcode (Xcode 15+ / iOS 16.0+ deployment target).
2. Select the **Luminol** target → **Signing & Capabilities** → choose your Apple Developer **Team** and update the **Bundle Identifier** if needed (e.g. `com.yourname.luminol`).
3. Build & run on a physical iPhone (BLE & GPS require real hardware).
4. Grant **Bluetooth** and **Location → Always** permissions so background auto-reconnect and GPS sync work with the screen locked.
5. On DC-S5, enable **Luminol → BLE Geotag (蓝牙定位) → BLE Geotag ON**, then tap **Scan & Pair** in the iOS app.
