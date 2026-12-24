// SPDX-License-Identifier: MPL-2.0
private final class Receiver {
    var received = 0
    var session: UInt64 = 0
}

private let receiver = Receiver()
exercise_media({ id in
    receiver.session = id
    let context = Unmanaged.passUnretained(receiver).toOpaque()
    arc_client_set_video_sink(id, { context, display, codec, key, time, data, count in
        let target = Unmanaged<Receiver>.fromOpaque(context!).takeUnretainedValue()
        precondition(display == 3 && codec == 1 && key && time == 720)
        precondition(Array(UnsafeBufferPointer(start: data, count: count)) == [0, 0, 0, 1, 0x65])
        target.received += 1
    }, context)
    let samples = [Float](repeating: 0.1, count: 480)
    precondition(arc_client_write_microphone(id, samples, samples.count) == samples.count)
}, { id in
    arc_client_set_video_sink(id, nil, nil)
    var samples = [Float](repeating: 0, count: 960)
    precondition(arc_client_read_audio(id, &samples, 480, 2) == 480)
    precondition(samples.contains { $0 != 0 })
})
precondition(receiver.received == 1)
var output = [Float](repeating: 1, count: 960)
precondition(arc_client_read_audio(receiver.session, &output, 480, 2) == 0)
precondition(output.allSatisfy { $0 == 0 })
precondition(arc_client_write_microphone(receiver.session, output, 480) == 0)
