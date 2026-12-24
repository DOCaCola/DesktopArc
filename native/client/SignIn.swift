// SPDX-License-Identifier: MPL-2.0
import Foundation

struct HostKey: Sendable, Equatable {
    let fingerprint, fingerprintDisplay, shortId: String

    init(_ raw: ArcHostKey) {
        fingerprint = String(cString: raw.fingerprint)
        fingerprintDisplay = String(cString: raw.display)
        shortId = String(cString: raw.short_id)
    }
}

struct HostIdentity: Sendable {
    let name: String
    let platform: HostPlatform
    let key: HostKey
}

enum SignInOption: Sendable {
    case hostAccount, pairedDevice, attendedApproval

    init(_ value: ArcSignInOption) {
        switch value {
        case ARC_HOST_ACCOUNT: self = .hostAccount
        case ARC_PAIRED_DEVICE: self = .pairedDevice
        case ARC_ATTENDED_APPROVAL: self = .attendedApproval
        default: preconditionFailure("Unknown sign-in option")
        }
    }
}

enum SignInFailure: Sendable {
    case unspecified, wrongCredentials, passwordChangeRequired, emptyPassword, tooManyAttempts
    case methodDisabled, notPaired, resumeExpired, hostError, computerInUse
    case declined, noOnePresent, notAnswered, busy

    init(_ value: ArcSignInFailure) {
        switch value {
        case ARC_WRONG_CREDENTIALS: self = .wrongCredentials
        case ARC_PASSWORD_CHANGE_REQUIRED: self = .passwordChangeRequired
        case ARC_EMPTY_PASSWORD: self = .emptyPassword
        case ARC_TOO_MANY_ATTEMPTS: self = .tooManyAttempts
        case ARC_METHOD_DISABLED: self = .methodDisabled
        case ARC_NOT_PAIRED: self = .notPaired
        case ARC_RESUME_EXPIRED: self = .resumeExpired
        case ARC_HOST_ERROR: self = .hostError
        case ARC_COMPUTER_IN_USE: self = .computerInUse
        case ARC_DECLINED: self = .declined
        case ARC_NO_ONE_PRESENT: self = .noOnePresent
        case ARC_NOT_ANSWERED: self = .notAnswered
        case ARC_BUSY: self = .busy
        case ARC_LOGIN_UNSPECIFIED: self = .unspecified
        default: preconditionFailure("Unknown sign-in failure")
        }
    }
}

enum SessionEnd: Equatable, Sendable {
    case disconnected, endedByHost, hostBusy, replaced, hostShutdown, hostUnreachable
    case hostKeyChanged(pinnedFingerprint: String, pinnedFingerprintDisplay: String,
                        presentedFingerprint: String, presentedFingerprintDisplay: String)
    case connectionLost, clientOutdated, hostOutdated, hostRestarted, accessRemoved
    case idleTimeout, timeLimit, failed

    init(_ reason: ArcSessionEnd, pinned: UnsafePointer<ArcHostKey>?, presented: UnsafePointer<ArcHostKey>?) {
        switch reason {
        case ARC_DISCONNECTED: self = .disconnected
        case ARC_ENDED_BY_HOST: self = .endedByHost
        case ARC_HOST_BUSY: self = .hostBusy
        case ARC_REPLACED: self = .replaced
        case ARC_HOST_SHUTDOWN: self = .hostShutdown
        case ARC_HOST_UNREACHABLE: self = .hostUnreachable
        case ARC_HOST_KEY_CHANGED:
            let old = HostKey(pinned!.pointee)
            let new = HostKey(presented!.pointee)
            self = .hostKeyChanged(pinnedFingerprint: old.fingerprint,
                                   pinnedFingerprintDisplay: old.fingerprintDisplay,
                                   presentedFingerprint: new.fingerprint,
                                   presentedFingerprintDisplay: new.fingerprintDisplay)
        case ARC_CONNECTION_LOST: self = .connectionLost
        case ARC_CLIENT_OUTDATED: self = .clientOutdated
        case ARC_HOST_OUTDATED: self = .hostOutdated
        case ARC_HOST_RESTARTED: self = .hostRestarted
        case ARC_ACCESS_REMOVED: self = .accessRemoved
        case ARC_SESSION_IDLE_TIMEOUT: self = .idleTimeout
        case ARC_SESSION_TIME_LIMIT: self = .timeLimit
        case ARC_SESSION_FAILED: self = .failed
        default: preconditionFailure("Unknown session end reason")
        }
    }
}

extension StreamSession {
    /// Compare the displayed groups with the host before confirming.
    /// Disconnect to decline. A changed key always ends the session.
    @discardableResult
    func confirmHostKey(_ key: HostKey) -> Bool {
        arc_stream_confirm_key(handle, key.fingerprint)
    }

    @discardableResult
    func signIn(userName: String, password: String, pairDevice: Bool) -> Bool {
        guard !userName.utf8.contains(0), !password.utf8.contains(0) else { return false }
        return arc_stream_sign_in(handle, userName, password, pairDevice)
    }

    @discardableResult
    func signInPairedDevice() -> Bool {
        arc_stream_sign_in_paired(handle)
    }

    @discardableResult
    func signInAttended(requesterName: String, control: Bool) -> Bool {
        guard !requesterName.utf8.contains(0) else { return false }
        return arc_stream_sign_in_attended(handle, requesterName, control)
    }
}
