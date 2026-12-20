import SwiftUI
import CoreLocation

struct ContentView: View {
    @EnvironmentObject private var manager: BLEGeotagManager
    @State private var showScanner = false
    @State private var showForgetConfirm = false

    var body: some View {
        NavigationStack {
            List {
                cameraStatusSection
                if manager.locationAuth != .authorizedAlways {
                    permissionBannerSection
                }
                liveTelemetrySection
                syncSettingsSection
                actionsSection
                logSection
            }
            .listStyle(.insetGrouped)
            .navigationTitle("Luminol")
            .toolbar {
                ToolbarItem(placement: .topBarTrailing) {
                    Button {
                        showScanner = true
                        manager.startScan()
                    } label: {
                        Label("Scan", systemImage: "dot.radiowaves.left.and.right")
                    }
                }
            }
            .sheet(isPresented: $showScanner, onDismiss: {
                manager.stopScan()
            }) {
                CameraScannerSheet(isPresented: $showScanner)
                    .environmentObject(manager)
            }
            .confirmationDialog(
                "Forget saved camera?",
                isPresented: $showForgetConfirm,
                titleVisibility: .visible
            ) {
                Button("Forget Camera", role: .destructive) {
                    manager.forgetCamera()
                }
                Button("Cancel", role: .cancel) {}
            } message: {
                Text("Background auto-reconnect will stop until you pair again.")
            }
        }
    }

    // MARK: - Sections

    private var cameraStatusSection: some View {
        Section("Camera Connection") {
            HStack(spacing: 14) {
                ZStack {
                    Circle()
                        .fill(statusColor.opacity(0.18))
                        .frame(width: 44, height: 44)
                    Image(systemName: statusIcon)
                        .font(.title3.weight(.semibold))
                        .foregroundStyle(statusColor)
                }

                VStack(alignment: .leading, spacing: 4) {
                    Text(manager.savedCameraName ?? "LUMIX DC-S5")
                        .font(.headline)
                    HStack(spacing: 6) {
                        Text(manager.phase.label)
                            .font(.subheadline)
                            .foregroundStyle(.secondary)
                        if let st = manager.cameraStatus, st.flags.contains(.lowPowerActive) {
                            Text("ECO BLE")
                                .font(.caption2.weight(.bold))
                                .padding(.horizontal, 6)
                                .padding(.vertical, 2)
                                .background(Color.green.opacity(0.2))
                                .foregroundStyle(.green)
                                .clipShape(Capsule())
                        }
                    }
                }

                Spacer()

                if manager.savedCameraID == nil {
                    Button("Pair") {
                        showScanner = true
                        manager.startScan()
                    }
                    .buttonStyle(.borderedProminent)
                    .controlSize(.small)
                }
            }
            .padding(.vertical, 4)

            if manager.savedCameraID != nil && !manager.phase.isConnected && manager.phase != .waitingForCamera {
                Button {
                    manager.reconnectSavedCamera()
                } label: {
                    Label("Reconnect Saved Camera", systemImage: "arrow.clockwise")
                }
            }
        }
    }

    private var permissionBannerSection: some View {
        Section {
            HStack(alignment: .top, spacing: 12) {
                Image(systemName: "location.slash.fill")
                    .foregroundStyle(.orange)
                    .font(.title3)
                VStack(alignment: .leading, spacing: 4) {
                    Text("Enable Always Location")
                        .font(.subheadline.weight(.semibold))
                    Text("Required so iOS can start GPS automatically when your camera powers on with the phone locked. GPS stays completely OFF while disconnected.")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    Button("Grant Permission") {
                        manager.requestLocationPermission()
                    }
                    .buttonStyle(.bordered)
                    .controlSize(.small)
                    .padding(.top, 4)
                }
            }
            .padding(.vertical, 2)
        }
    }

    private var liveTelemetrySection: some View {
        Section("Live Geotag Telemetry") {
            if let loc = manager.lastLocation {
                LabeledContent("Coordinates") {
                    Text(formatCoordinates(loc.coordinate))
                        .font(.system(.subheadline, design: .monospaced))
                }
                LabeledContent("Altitude / Accuracy") {
                    Text("\(Int(loc.altitude.rounded())) m  (±\(Int(loc.horizontalAccuracy.rounded())) m)")
                        .font(.system(.subheadline, design: .monospaced))
                }
            } else {
                LabeledContent("Coordinates", value: manager.phase.isConnected ? "Acquiring GPS..." : "GPS Idle (0% drain)")
            }

            if let sent = manager.lastFixSentAt {
                LabeledContent("Last GPS Push") {
                    Text(sent, style: .relative)
                        .foregroundStyle(.secondary)
                }
            }

            if let st = manager.cameraStatus {
                LabeledContent("Camera EXIF Buffer") {
                    Text(st.flags.contains(.hasFix) ? "Active" : "Empty")
                        .foregroundStyle(st.flags.contains(.hasFix) ? .green : .secondary)
                }
                LabeledContent("Camera RX Counters") {
                    Text("GPS \(st.gpsRxCount)  ·  CLK \(st.clkSyncCount)")
                        .font(.system(.subheadline, design: .monospaced))
                }
            } else {
                LabeledContent("Session Sent") {
                    Text("GPS \(manager.totalFixesSent)  ·  CLK \(manager.totalClocksSent)")
                        .font(.system(.subheadline, design: .monospaced))
                        .foregroundStyle(.secondary)
                }
            }
        }
    }

    private var syncSettingsSection: some View {
        Section {
            Picker("Power Profile", selection: $manager.powerMode) {
                ForEach(SyncPowerMode.allCases) { mode in
                    Text(mode.title).tag(mode)
                }
            }
            .pickerStyle(.segmented)

            Text(manager.powerMode.subtitle)
                .font(.caption)
                .foregroundStyle(.secondary)

            Toggle("Auto Clock & Timezone Sync", isOn: $manager.autoClockSync)
            Toggle("Background Auto-Reconnect", isOn: $manager.autoReconnect)
        } header: {
            Text("Sync & Power")
        } footer: {
            Text("Keep Luminol suspended in the background (do not force-swipe it away) so iOS can automatically reconnect when DC-S5 powers on.")
        }
    }

    private var actionsSection: some View {
        Section("Controls") {
            Button {
                manager.syncNow()
            } label: {
                Label("Push Location & Time Now", systemImage: "paperplane.fill")
            }
            .disabled(!manager.phase.isConnected)

            Button {
                manager.clearCameraFix()
            } label: {
                Label("Clear Camera EXIF Location", systemImage: "xmark.circle")
            }
            .disabled(!manager.phase.isConnected)

            if manager.savedCameraID != nil {
                Button(role: .destructive) {
                    showForgetConfirm = true
                } label: {
                    Label("Forget Saved Camera", systemImage: "trash")
                }
            }
        }
    }

    private var logSection: some View {
        Section("Activity Log") {
            if manager.logs.isEmpty {
                Text("No events yet")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            } else {
                ForEach(manager.logs.prefix(20)) { entry in
                    HStack(alignment: .firstTextBaseline, spacing: 8) {
                        Text(entry.timestamp, format: .dateTime.hour().minute().second())
                            .font(.system(.caption2, design: .monospaced))
                            .foregroundStyle(.secondary)
                        Text(entry.message)
                            .font(.system(.caption, design: .monospaced))
                    }
                }
            }
        }
    }

    // MARK: - Helpers

    private var statusColor: Color {
        switch manager.phase {
        case .connected:            return .green
        case .waitingForCamera, .connecting, .discovering, .scanning:
            return .orange
        case .unpaired:             return .gray
        case .bluetoothUnavailable: return .red
        }
    }

    private var statusIcon: String {
        switch manager.phase {
        case .connected:            return "camera.aperture"
        case .waitingForCamera:     return "antenna.radiowaves.left.and.right"
        case .connecting, .discovering, .scanning:
            return "dot.radiowaves.left.and.right"
        case .unpaired:             return "camera"
        case .bluetoothUnavailable: return "exclamationmark.triangle.fill"
        }
    }

    private func formatCoordinates(_ c: CLLocationCoordinate2D) -> String {
        let latH = c.latitude >= 0 ? "N" : "S"
        let lonH = c.longitude >= 0 ? "E" : "W"
        return String(format: "%.5f°%@ %.5f°%@", abs(c.latitude), latH, abs(c.longitude), lonH)
    }
}

private struct CameraScannerSheet: View {
    @EnvironmentObject private var manager: BLEGeotagManager
    @Binding var isPresented: Bool

    var body: some View {
        NavigationStack {
            List {
                Section {
                    if manager.discoveredCameras.isEmpty {
                        HStack(spacing: 12) {
                            ProgressView()
                            VStack(alignment: .leading, spacing: 2) {
                                Text("Searching for Luminol-S5...")
                                    .font(.subheadline)
                                Text("Enable Luminol → BLE Geotag on your DC-S5.")
                                    .font(.caption)
                                    .foregroundStyle(.secondary)
                            }
                        }
                        .padding(.vertical, 6)
                    } else {
                        ForEach(manager.discoveredCameras) { cam in
                            Button {
                                manager.selectAndConnect(cameraID: cam.id)
                                isPresented = false
                            } label: {
                                HStack {
                                    VStack(alignment: .leading, spacing: 2) {
                                        Text(cam.name)
                                            .font(.headline)
                                            .foregroundStyle(.primary)
                                        Text(cam.id.uuidString.prefix(13) + "...")
                                            .font(.caption2)
                                            .foregroundStyle(.secondary)
                                    }
                                    Spacer()
                                    Text("\(cam.rssi) dBm")
                                        .font(.system(.caption, design: .monospaced))
                                        .foregroundStyle(.secondary)
                                }
                            }
                        }
                    }
                } header: {
                    Text("Nearby Cameras")
                }
            }
            .navigationTitle("Pair Camera")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Close") {
                        manager.stopScan()
                        isPresented = false
                    }
                }
            }
        }
    }
}
