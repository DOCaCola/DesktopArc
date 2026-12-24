// SPDX-License-Identifier: MPL-2.0
import Foundation

extension AccessRole {
    init(_ role: ArcAccessRole) {
        switch role {
        case ARC_OWNER: self = .owner
        case ARC_CONTROLLER: self = .controller
        case ARC_VIEWER: self = .viewer
        default: preconditionFailure("Unknown access role")
        }
    }
}

struct SessionParticipant: Sendable, Equatable {
    let id: UInt32
    let name, deviceName: String
    let role: AccessRole
    let ownsInput, isYou: Bool

    init(_ item: ArcParticipant) {
        id = item.id
        name = String(cString: item.name)
        deviceName = String(cString: item.device_name)
        role = AccessRole(item.role)
        ownsInput = item.owns_input
        isYou = item.is_you
    }
}

struct ParticipantPlacement: Sendable, Equatable {
    let participant, display, x, y: UInt32
    let visible: Bool
}

struct CursorPlacement: Sendable, Equatable {
    let display, x, y: UInt32
    let visible: Bool
}

extension CursorShape {
    init(hash: UInt64, image: ArcCursorShape) {
        let width = Int(image.width), height = Int(image.height)
        self.init(hash: hash, width: width, height: height,
                  hotspot: CGPoint(x: Int(image.hotspot_x), y: Int(image.hotspot_y)),
                  scalePercent: Int(image.scale_percent),
                  argb: Array(UnsafeBufferPointer(start: image.argb, count: width * height * 4)),
                  inversionMask: Array(UnsafeBufferPointer(start: image.mask, count: image.mask_size)))
    }
}

enum SessionEndWarningReason: Sendable { case idleTimeout, timeLimit }

struct MediaRelay: Sendable, Equatable {
    let server, `protocol`: String
}

struct MediaRoute: Sendable, Equatable {
    let localAddress, remoteAddress, `protocol`: String
    let relay: MediaRelay?

    init(_ route: ArcMediaRoute) {
        localAddress = String(cString: route.local_address)
        remoteAddress = String(cString: route.remote_address)
        self.protocol = String(cString: route.protocol)
        relay = route.relayed ? MediaRelay(server: String(cString: route.server),
                                            protocol: String(cString: route.relay_protocol)) : nil
    }
}

struct StreamStatistics: Sendable, Equatable {
    let display: UInt32
    let encoder: String
    let targetKbps, estimateKbps, sentKbps, encodedFrames, encodeP50Us, encodeP95Us: UInt32
    let receivedFps: Float
    let receivedKbps, keyframeRequests, arrivalP50Us, arrivalMaxUs, roundTripUs: UInt32
    let lossFraction: Float
    let route: MediaRoute?

    init(_ sample: ArcStreamReport) {
        display = sample.display
        encoder = String(cString: sample.encoder)
        targetKbps = sample.target_kbps
        estimateKbps = sample.estimate_kbps
        sentKbps = sample.sent_kbps
        encodedFrames = sample.encoded_frames
        encodeP50Us = sample.encode_p50_us
        encodeP95Us = sample.encode_p95_us
        receivedFps = sample.received_fps
        receivedKbps = sample.received_kbps
        keyframeRequests = sample.keyframe_requests
        arrivalP50Us = sample.arrival_p50_us
        arrivalMaxUs = sample.arrival_max_us
        roundTripUs = sample.round_trip_us
        lossFraction = sample.loss_fraction
        route = sample.route.map { MediaRoute($0.pointee) }
    }
}
