import Foundation
import CoreBluetooth
import CoreLocation

/// Binary BLE GATT wire protocol shared with DC-S5 `plugins/geotag.c` & `s5_geo_core.h`.
/// All packets fit inside a single 20-byte BLE 4.0 ATT PDU (zero L2CAP fragmentation).
enum GeotagProtocol {
    // Primary 128-bit Service UUID (advertised in 31B ADV_IND for iOS background restoration)
    static let serviceUUID       = CBUUID(string: "7C4E0001-5A3B-4D9E-9F1A-6C8D2B4E0001")
    static let gpsFixCharUUID    = CBUUID(string: "7C4E0002-5A3B-4D9E-9F1A-6C8D2B4E0001")
    static let timeSyncCharUUID  = CBUUID(string: "7C4E0003-5A3B-4D9E-9F1A-6C8D2B4E0001")
    static let camStatusCharUUID = CBUUID(string: "7C4E0004-5A3B-4D9E-9F1A-6C8D2B4E0001")

    /// Unix timestamp for 1980-01-06 00:00:00 UTC (DC-S5 native GPS epoch base).
    static let gpsEpochUnixOffset: Int64 = 315_964_800
    /// Upper guard matching `GEO_EPOCH_MAX` (0xFFFFFFFF - 432000).
    static let gpsEpochMax: UInt32 = 0xFFF9_687F

    struct StatusFlags: OptionSet, Equatable {
        let rawValue: UInt8
        static let hasFix         = StatusFlags(rawValue: 1 << 0)
        static let clockSyncOn    = StatusFlags(rawValue: 1 << 1)
        static let lowPowerActive = StatusFlags(rawValue: 1 << 2)
        static let geotagEnabled  = StatusFlags(rawValue: 1 << 3)
    }

    enum CameraCommand: UInt8, Equatable {
        case info     = 0x00
        case needFix  = 0x01
        case needTime = 0x02
        case timeAck  = 0x03
    }

    struct CameraStatus: Equatable {
        let protoVersion: UInt8
        let flags: StatusFlags
        let command: CameraCommand
        let fixAgeSeconds: Int?
        let gpsRxCount: UInt16
        let clkSyncCount: UInt16
    }

    /// Encode a 16-byte LE native DC-S5 GPS packet (`S5GpsPkt16`).
    /// Returns `nil` for invalid or Null Island (0, 0) coordinates.
    static func encodeGPSFix(
        latitude: Double,
        longitude: Double,
        altitudeMeters: Double,
        timestamp: Date
    ) -> Data? {
        guard latitude.isFinite, longitude.isFinite else { return nil }
        guard (-90.0...90.0).contains(latitude), (-180.0...180.0).contains(longitude) else { return nil }

        let lat1e7 = Int32(clamping: Int64((latitude * 1e7).rounded()))
        let lon1e7 = Int32(clamping: Int64((longitude * 1e7).rounded()))
        guard !(lat1e7 == 0 && lon1e7 == 0) else { return nil }

        let unixSec = Int64(floor(timestamp.timeIntervalSince1970))
        let delta = max(Int64(0), unixSec - gpsEpochUnixOffset)
        let epochSec = UInt32(min(Int64(gpsEpochMax), delta))

        let clampedAlt = altitudeMeters.isFinite
            ? Int16(clamping: Int64(min(30_000.0, max(-1_000.0, altitudeMeters.rounded()))))
            : Int16(0)

        var data = Data(capacity: 16)
        appendLE(epochSec, to: &data)
        appendLE(UInt32(bitPattern: lat1e7), to: &data)
        appendLE(UInt32(bitPattern: lon1e7), to: &data)
        appendLE(UInt16(bitPattern: clampedAlt), to: &data)
        data.append(0x41) // 'A' = valid
        data.append(0x00) // pad
        return data
    }

    /// Encode a 16-byte LE explicit clear packet (`status = 'V'`).
    static func encodeGPSClear() -> Data {
        var data = Data(repeating: 0, count: 16)
        data[14] = 0x56 // 'V' = clear active camera fix
        return data
    }

    /// Encode a 10-byte LE UTC + standard timezone offset + DST packet (`geo_parse_time10`).
    static func encodeTimeSync(date: Date, timeZone: TimeZone = .current) -> Data? {
        var cal = Calendar(identifier: .gregorian)
        cal.timeZone = TimeZone(secondsFromGMT: 0)!
        let comps = cal.dateComponents([.year, .month, .day, .hour, .minute, .second], from: date)
        guard
            let year = comps.year, (2000...2099).contains(year),
            let month = comps.month, (1...12).contains(month),
            let day = comps.day, (1...31).contains(day),
            let hour = comps.hour, (0...23).contains(hour),
            let minute = comps.minute, (0...59).contains(minute),
            let second = comps.second, (0...59).contains(second)
        else { return nil }

        // DC-S5 stores base (standard) timezone area + separate DST flag (+1h).
        let isDST = timeZone.isDaylightSavingTime(for: date)
        let dstSec = isDST ? Int(timeZone.daylightSavingTimeOffset(for: date)) : 0
        let stdOffsetMin = max(-720, min(840, (timeZone.secondsFromGMT(for: date) - dstSec) / 60))

        var data = Data(capacity: 10)
        appendLE(UInt16(year), to: &data)
        data.append(UInt8(month))
        data.append(UInt8(day))
        data.append(UInt8(hour))
        data.append(UInt8(minute))
        data.append(UInt8(second))
        appendLE(UInt16(bitPattern: Int16(stdOffsetMin)), to: &data)
        data.append(isDST ? 1 : 0)
        return data
    }

    /// Decode an 8-byte LE `CAM_STATUS` characteristic value.
    static func decodeCameraStatus(_ data: Data) -> CameraStatus? {
        guard data.count >= 8 else { return nil }
        let proto = data[0]
        let flags = StatusFlags(rawValue: data[1])
        let cmd = CameraCommand(rawValue: data[2]) ?? .info
        let ageDiv2 = data[3]
        let ageSec: Int? = (ageDiv2 == 0xFF) ? nil : Int(ageDiv2) * 2
        let gpsCnt = UInt16(data[4]) | (UInt16(data[5]) << 8)
        let clkCnt = UInt16(data[6]) | (UInt16(data[7]) << 8)
        return CameraStatus(
            protoVersion: proto,
            flags: flags,
            command: cmd,
            fixAgeSeconds: ageSec,
            gpsRxCount: gpsCnt,
            clkSyncCount: clkCnt
        )
    }

    private static func appendLE(_ value: UInt16, to data: inout Data) {
        var le = value.littleEndian
        withUnsafeBytes(of: &le) { data.append(contentsOf: $0) }
    }

    private static func appendLE(_ value: UInt32, to data: inout Data) {
        var le = value.littleEndian
        withUnsafeBytes(of: &le) { data.append(contentsOf: $0) }
    }
}
