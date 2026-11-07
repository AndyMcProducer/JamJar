#include "OpusIntervalCodec.h"

#include <array>
#include <cmath>
#include <iostream>

namespace
{

bool expect (bool condition, const char* description)
{
    if (condition)
        return true;

    std::cerr << "FAILED: " << description << '\n';
    return false;
}

} // namespace

int main()
{
    using namespace ninjam;

    const auto selfTest = runOpusIntervalCodecSelfTest();
    if (! expect (selfTest.status.succeeded() && selfTest.encodedBytes > 0
                     && std::isfinite (selfTest.largestDecodedSample),
                  "48 kHz / 20 ms Opus round trip"))
        return 1;

    OpusIntervalCodecSettings settings;
    settings.channels = 1;
    settings.bitrateBps = 64'000;

    OpusIntervalEncoder encoder;
    OpusIntervalDecoder decoder;
    if (! expect (encoder.configure (settings).succeeded()
                 && decoder.configure (settings).succeeded(),
                 "codec configuration"))
        return 1;

    std::array<float, opusSamplesPerFrame> pcm {};
    for (std::size_t index = 0; index < pcm.size(); ++index)
        pcm[index] = static_cast<float> (0.2 * std::sin (static_cast<double> (index) * 0.01));

    OpusPacketBuffer packet {};
    OpusEncodedFrame encoded;
    const OpusPcmFrame source {
        { 11, 5, 5 * opusSamplesPerFrame, 2'345'600 }, settings.channels, pcm
    };
    if (! expect (encoder.encode (source, packet, encoded).succeeded(),
                 "encoded frame"))
        return 1;

    std::array<float, opusSamplesPerFrame> output {};
    OpusDecodedFrame decoded;
    if (! expect (decoder.decode (encoded, output, decoded).succeeded()
                 && decoded.timing.intervalId == source.timing.intervalId
                 && decoded.timing.frameIndex == source.timing.frameIndex
                 && ! decoded.generatedByPacketLossConcealment,
                 "decode preserves interval frame timing"))
        return 1;

    OpusDecodedFrame concealed;
    if (! expect (decoder.decodeMissingFrame (
                         { 11, 6, 6 * opusSamplesPerFrame, 2'365'600 }, output, concealed).succeeded()
                 && concealed.generatedByPacketLossConcealment,
                 "packet-loss concealment retains the shared interval clock"))
        return 1;

    const OpusPcmFrame invalidTiming {
        { 11, 7, 123, 2'385'600 }, settings.channels, pcm
    };
    if (! expect (encoder.encode (invalidTiming, packet, encoded).error
                     == OpusCodecError::frameMetadataInvalid,
                 "misaligned frame timing rejected"))
        return 1;

    std::cout << "OpusIntervalCodec tests passed\n";
    return 0;
}
