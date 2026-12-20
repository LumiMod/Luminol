import XCTest
@testable import Luminol

final class GeotagProtocolTests: XCTestCase {
    func testEncodeGPSFixMatchesDCS5Native16B() throws {
        // 2025-12-17 09:46:40 UTC -> unix 1765964800 -> gps_epoch = 1450000000
        let ts = Date(timeIntervalSince1970: Double(GeotagProtocol.gpsEpochUnixOffset + 1_450_000_000))
        let pkt = try XCTUnwrap(
            GeotagProtocol.encodeGPSFix(
                latitude: 35.6812362,
                longitude: 139.7671248,
                altitudeMeters: 42.4,
                timestamp: ts
            )
        )
        XCTAssertEqual(pkt.count, 16)
        XCTAssertEqual(readU32LE(pkt, 0), 1_450_000_000)
        XCTAssertEqual(Int32(bitPattern: readU32LE(pkt, 4)), 356_812_362)
        XCTAssertEqual(Int32(bitPattern: readU32LE(pkt, 8)), 1_397_671_248)
        XCTAssertEqual(Int16(bitPattern: readU16LE(pkt, 12)), 42)
        XCTAssertEqual(pkt[14], 0x41) // 'A'
        XCTAssertEqual(pkt[15], 0x00)
    }

    func testEncodeGPSRejectsNullIslandAndOutOfRange() {
        let now = Date()
        XCTAssertNil(GeotagProtocol.encodeGPSFix(latitude: 0, longitude: 0, altitudeMeters: 0, timestamp: now))
        XCTAssertNil(GeotagProtocol.encodeGPSFix(latitude: 91, longitude: 10, altitudeMeters: 0, timestamp: now))
        XCTAssertNil(GeotagProtocol.encodeGPSFix(latitude: 10, longitude: -181, altitudeMeters: 0, timestamp: now))
    }

    func testEncodeGPSClear() {
        let pkt = GeotagProtocol.encodeGPSClear()
        XCTAssertEqual(pkt.count, 16)
        XCTAssertEqual(pkt[14], 0x56) // 'V'
    }

    func testEncodeTimeSyncUTCAndDST() throws {
        // 2026-07-04 12:34:56 UTC in America/New_York (EDT: standard UTC-5 = -300 min, DST = 1)
        var cal = Calendar(identifier: .gregorian)
        cal.timeZone = TimeZone(secondsFromGMT: 0)!
        let date = try XCTUnwrap(cal.date(from: DateComponents(year: 2026, month: 7, day: 4, hour: 12, minute: 34, second: 56)))
        let ny = try XCTUnwrap(TimeZone(identifier: "America/New_York"))
        let pkt = try XCTUnwrap(GeotagProtocol.encodeTimeSync(date: date, timeZone: ny))

        XCTAssertEqual(pkt.count, 10)
        XCTAssertEqual(readU16LE(pkt, 0), 2026)
        XCTAssertEqual(pkt[2], 7)
        XCTAssertEqual(pkt[3], 4)
        XCTAssertEqual(pkt[4], 12)
        XCTAssertEqual(pkt[5], 34)
        XCTAssertEqual(pkt[6], 56)
        XCTAssertEqual(Int16(bitPattern: readU16LE(pkt, 7)), -300)
        XCTAssertEqual(pkt[9], 1)
    }

    func testDecodeCameraStatus() throws {
        let raw = Data([0x01, 0x0F, 0x01, 0x05, 0x2A, 0x00, 0x03, 0x00])
        let st = try XCTUnwrap(GeotagProtocol.decodeCameraStatus(raw))
        XCTAssertEqual(st.protoVersion, 1)
        XCTAssertTrue(st.flags.contains(.hasFix))
        XCTAssertTrue(st.flags.contains(.lowPowerActive))
        XCTAssertEqual(st.command, .needFix)
        XCTAssertEqual(st.fixAgeSeconds, 10)
        XCTAssertEqual(st.gpsRxCount, 42)
        XCTAssertEqual(st.clkSyncCount, 3)
    }

    private func readU16LE(_ data: Data, _ offset: Int) -> UInt16 {
        UInt16(data[offset]) | (UInt16(data[offset + 1]) << 8)
    }

    private func readU32LE(_ data: Data, _ offset: Int) -> UInt32 {
        UInt32(data[offset])
            | (UInt32(data[offset + 1]) << 8)
            | (UInt32(data[offset + 2]) << 16)
            | (UInt32(data[offset + 3]) << 24)
    }
}
