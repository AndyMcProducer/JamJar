#include "Vp8IntervalCodec.h"

#include <juce_core/juce_core.h>

#if NINJAM_HAS_VPX
    #include <vpx/vp8cx.h>
    #include <vpx/vp8dx.h>
    #include <vpx/vpx_decoder.h>
    #include <vpx/vpx_encoder.h>
    #include <vpx/vpx_image.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace ninjam
{

namespace
{

[[nodiscard]] bool vp8Compiled() noexcept
{
#if NINJAM_HAS_VPX
    return true;
#else
    return false;
#endif
}

#if NINJAM_HAS_VPX
[[nodiscard]] Vp8CodecStatus vpxStatus (vpx_codec_err_t error,
                                        Vp8CodecError failureError,
                                        vpx_codec_ctx_t* context = nullptr)
{
    if (error == VPX_CODEC_OK)
        return Vp8CodecStatus::ok();

    auto message = std::string { vpx_codec_err_to_string (error) };
    if (context != nullptr)
    {
        if (const auto* detail = vpx_codec_error_detail (context); detail != nullptr)
        {
            message += ": ";
            message += detail;
        }
    }
    return Vp8CodecStatus::failure (failureError, std::move (message));
}
#endif

} // namespace

Vp8CodecStatus Vp8CodecStatus::ok() noexcept
{
    return {};
}

Vp8CodecStatus Vp8CodecStatus::failure (const Vp8CodecError error, std::string message)
{
    Vp8CodecStatus status;
    status.error = error;
    status.message = std::move (message);
    return status;
}

bool Vp8IntervalCodecSettings::isValid() const noexcept
{
    return width >= 2 && width <= 4096 && (width % 2) == 0
        && height >= 2 && height <= 4096 && (height % 2) == 0
        && std::isfinite (frameRate) && frameRate >= 1.0 && frameRate <= 120.0
        && bitrateBps >= 32'000 && bitrateBps <= 50'000'000
        && cpuUsed <= 16;
}

bool vp8IntervalCodecAvailable() noexcept
{
    return vp8Compiled();
}

// ---------------------------------------------------------------------------
// Encoder
// ---------------------------------------------------------------------------

struct Vp8IntervalEncoder::Impl
{
#if NINJAM_HAS_VPX
    vpx_codec_ctx_t codec {};
    vpx_codec_enc_cfg_t config {};
    bool initialised = false;
    bool keyframePending = false;
    Vp8IntervalCodecSettings settings;
#endif
};

Vp8IntervalEncoder::Vp8IntervalEncoder() : impl (new Impl {}) {}
Vp8IntervalEncoder::~Vp8IntervalEncoder() { close(); delete impl; }

void Vp8IntervalEncoder::close() noexcept
{
#if NINJAM_HAS_VPX
    if (impl->initialised)
        vpx_codec_destroy (&impl->codec);
    impl->initialised = false;
    impl->keyframePending = false;
#endif
}

bool Vp8IntervalEncoder::isConfigured() const noexcept
{
#if NINJAM_HAS_VPX
    return impl->initialised;
#else
    return false;
#endif
}

Vp8CodecStatus Vp8IntervalEncoder::configure (const Vp8IntervalCodecSettings& settings)
{
    if (! vp8Compiled())
        return Vp8CodecStatus::failure (Vp8CodecError::notCompiled,
                                        "This JamJar build was compiled without libvpx.");
    if (! settings.isValid())
        return Vp8CodecStatus::failure (Vp8CodecError::invalidDimensions,
                                        "VP8 interval settings are outside the supported bounds.");

#if NINJAM_HAS_VPX
    close();

    Impl replacement;
    auto result = vpx_codec_enc_config_default (vpx_codec_vp8_cx(), &replacement.config, 0);
    if (result != VPX_CODEC_OK)
        return vpxStatus (result, Vp8CodecError::encoderConfigurationFailed);

    auto& cfg = replacement.config;
    cfg.g_w = settings.width;
    cfg.g_h = settings.height;
    // One timebase tick is one frame duration; PTSs are frame indices.
    cfg.g_timebase.num = 1;
    cfg.g_timebase.den = static_cast<unsigned int> (std::llround (settings.frameRate));
    cfg.rc_target_bitrate = settings.bitrateBps / 1000;
    cfg.g_lag_in_frames = 0;              // no lookahead: every frame is independent
    cfg.g_error_resilient = settings.errorResilient ? 1 : 0;
    cfg.g_threads = 1;
    cfg.rc_end_usage = VPX_CBR;           // constant-ish rate for interval budgeting

    result = vpx_codec_enc_init (&replacement.codec, vpx_codec_vp8_cx(), &cfg, 0);
    if (result != VPX_CODEC_OK)
        return vpxStatus (result, Vp8CodecError::encoderCreationFailed);

    // Best-speed/quality trade-off knob; older libvpx builds ignore unknown
    // controls, so failures here are non-fatal.
    (void) vpx_codec_control (&replacement.codec, VP8E_SET_CPUUSED,
                              static_cast<int> (settings.cpuUsed));

    *impl = std::move (replacement);
    impl->settings = settings;
    impl->initialised = true;
    impl->keyframePending = true; // first frame must be a keyframe
    return Vp8CodecStatus::ok();
#else
    return Vp8CodecStatus::failure (Vp8CodecError::notCompiled);
#endif
}

void Vp8IntervalEncoder::requestKeyframe()
{
#if NINJAM_HAS_VPX
    if (impl->initialised)
        impl->keyframePending = true;
#endif
}

Vp8CodecStatus Vp8IntervalEncoder::encode (const Vp8SourceFrame& frame,
                                           std::vector<std::uint8_t>& output,
                                           Vp8EncodedFrame& encoded)
{
#if NINJAM_HAS_VPX
    const auto offset = output.size();
    // libvpx frame output for one 1080p frame is bounded well under 1 MiB at
    // our bitrate caps; grow once rather than per packet.
    output.resize (offset + impl->settings.width * impl->settings.height / 2
                   + 64 * 1024);
    std::size_t used = 0;
    auto status = encode (frame, std::span<std::uint8_t> { output.data() + offset,
                                                          output.size() - offset },
                          used, encoded);
    output.resize (offset + used);
    return status;
#else
    juce::ignoreUnused (frame, output, encoded);
    return Vp8CodecStatus::failure (Vp8CodecError::notCompiled);
#endif
}

Vp8CodecStatus Vp8IntervalEncoder::encode (const Vp8SourceFrame& frame,
                                           const std::span<std::uint8_t> storage,
                                           std::size_t& usedBytes,
                                           Vp8EncodedFrame& encoded)
{
    usedBytes = 0;
#if NINJAM_HAS_VPX
    if (! impl->initialised)
        return Vp8CodecStatus::failure (Vp8CodecError::notConfigured);

    const auto& s = impl->settings;
    if (frame.y == nullptr || frame.u == nullptr || frame.v == nullptr
        || frame.strideY <= 0 || frame.strideU <= 0 || frame.strideV <= 0)
        return Vp8CodecStatus::failure (Vp8CodecError::imageBufferInvalid,
                                        "VP8 source frame planes are missing.");

    // Wrap the caller's I420 planes without copying. vpx_img_wrap only fills
    // plane 0, so the remaining planes and geometry are assigned directly.
    vpx_image_t image {};
    if (! vpx_img_wrap (&image, VPX_IMG_FMT_I420,
                        static_cast<unsigned int> (s.width),
                        static_cast<unsigned int> (s.height),
                        frame.strideY,
                        const_cast<std::uint8_t*> (frame.y)))
        return Vp8CodecStatus::failure (Vp8CodecError::imageBufferInvalid,
                                        "vpx_img_wrap rejected the source geometry.");
    image.planes[1] = const_cast<std::uint8_t*> (frame.u);
    image.planes[2] = const_cast<std::uint8_t*> (frame.v);
    image.stride[1] = frame.strideU;
    image.stride[2] = frame.strideV;
    image.fmt = VPX_IMG_FMT_I420;

    const auto flags = (frame.forceKeyframe || impl->keyframePending)
        ? VPX_EFLAG_FORCE_KF : 0;

    auto result = vpx_codec_encode (&impl->codec, &image,
                                    frame.pts, frame.duration, flags,
                                    VPX_DL_REALTIME);
    if (result != VPX_CODEC_OK)
        return vpxStatus (result, Vp8CodecError::encodeFailed, &impl->codec);

    // Drain all frame packets libvpx produced for this input.
    vpx_codec_iter_t iterator = nullptr;
    const vpx_codec_cx_pkt_t* packet = nullptr;
    bool produced = false;
    while ((packet = vpx_codec_get_cx_data (&impl->codec, &iterator)) != nullptr)
    {
        if (packet->kind != VPX_CODEC_CX_FRAME_PKT)
            continue;

        const auto bytes = packet->data.frame.sz;
        if (bytes == 0 || bytes > storage.size())
            return Vp8CodecStatus::failure (Vp8CodecError::packetBufferTooSmall,
                                            "A VP8 frame exceeded the caller's packet buffer.");
        std::memcpy (storage.data(), packet->data.frame.buf, bytes);
        usedBytes = bytes;
        produced = true;

        encoded.pts = frame.pts;
        encoded.duration = frame.duration;
        encoded.keyframe = (packet->data.frame.flags & VPX_FRAME_IS_KEY) != 0
                        || impl->keyframePending;
        encoded.payload = storage.first (bytes);
    }

    impl->keyframePending = false;
    if (! produced)
        return Vp8CodecStatus::failure (Vp8CodecError::encodeNoOutput,
                                        "libvpx accepted the frame but produced no packet.");

    return Vp8CodecStatus::ok();
#else
    juce::ignoreUnused (frame, storage, usedBytes, encoded);
    return Vp8CodecStatus::failure (Vp8CodecError::notCompiled);
#endif
}

// ---------------------------------------------------------------------------
// Decoder
// ---------------------------------------------------------------------------

struct Vp8IntervalDecoder::Impl
{
#if NINJAM_HAS_VPX
    vpx_codec_ctx_t codec {};
    bool initialised = false;
#endif
};

Vp8IntervalDecoder::Vp8IntervalDecoder() : impl (new Impl {}) {}
Vp8IntervalDecoder::~Vp8IntervalDecoder() { close(); delete impl; }

void Vp8IntervalDecoder::close() noexcept
{
#if NINJAM_HAS_VPX
    if (impl->initialised)
        vpx_codec_destroy (&impl->codec);
    impl->initialised = false;
#endif
}

bool Vp8IntervalDecoder::isConfigured() const noexcept
{
#if NINJAM_HAS_VPX
    return impl->initialised;
#else
    return false;
#endif
}

Vp8CodecStatus Vp8IntervalDecoder::configure()
{
    if (! vp8Compiled())
        return Vp8CodecStatus::failure (Vp8CodecError::notCompiled,
                                        "This JamJar build was compiled without libvpx.");

#if NINJAM_HAS_VPX
    close();
    auto result = vpx_codec_dec_init (&impl->codec, vpx_codec_vp8_dx(), nullptr, 0);
    if (result != VPX_CODEC_OK)
        return vpxStatus (result, Vp8CodecError::decoderCreationFailed);
    impl->initialised = true;
    return Vp8CodecStatus::ok();
#else
    return Vp8CodecStatus::failure (Vp8CodecError::notCompiled);
#endif
}

Vp8CodecStatus Vp8IntervalDecoder::decode (const std::span<const std::uint8_t> frame,
                                           const Vp8DecodedFrame& decoded)
{
    if (frame.empty())
        return Vp8CodecStatus::failure (Vp8CodecError::decodeFailed,
                                        "A VP8 interval access unit was empty.");

#if NINJAM_HAS_VPX
    if (! impl->initialised)
        return Vp8CodecStatus::failure (Vp8CodecError::notConfigured);

    if (decoded.y == nullptr || decoded.u == nullptr || decoded.v == nullptr
        || decoded.strideY <= 0 || decoded.strideU <= 0 || decoded.strideV <= 0
        || decoded.width == 0 || decoded.height == 0)
        return Vp8CodecStatus::failure (Vp8CodecError::outputBufferTooSmall,
                                        "The VP8 output planes are missing.");

    // VP8 frame tag: bit 0 of byte 0 is the frame type (0 = keyframe).
    const bool keyframe = (frame[0] & 0x01) == 0;

    // deadline = VPX_DL_REALTIME keeps the decoder from spending extra
    // cycles on error-resilience paths we do not need for interval takes.
    auto result = vpx_codec_decode (&impl->codec,
                                    frame.data(), frame.size(),
                                    nullptr, VPX_DL_REALTIME);
    if (result != VPX_CODEC_OK)
        return vpxStatus (result, Vp8CodecError::decodeFailed, &impl->codec);

    vpx_codec_iter_t iterator = nullptr;
    vpx_image_t* image = nullptr;
    while ((image = vpx_codec_get_frame (&impl->codec, &iterator)) != nullptr)
    {
        if (image->fmt != VPX_IMG_FMT_I420
            || image->d_w != static_cast<int> (decoded.width)
            || image->d_h != static_cast<int> (decoded.height)
            || image->planes[0] == nullptr || image->planes[1] == nullptr
            || image->planes[2] == nullptr)
            return Vp8CodecStatus::failure (Vp8CodecError::decodedImageInvalid,
                                            "libvpx returned an unexpected image format or size.");

        const auto planeBytes = static_cast<std::size_t> (decoded.strideY)
                              * static_cast<std::size_t> (decoded.height);
        if (planeBytes == 0)
            return Vp8CodecStatus::failure (Vp8CodecError::outputBufferTooSmall);

        for (int row = 0; row < static_cast<int> (decoded.height); ++row)
            std::memcpy (decoded.y + static_cast<std::size_t> (row) * decoded.strideY,
                         image->planes[0] + static_cast<std::size_t> (row) * image->stride[0],
                         static_cast<std::size_t> (decoded.width));

        const auto chromaHeight = decoded.height / 2;
        const auto chromaWidth = decoded.width / 2;
        for (int row = 0; row < static_cast<int> (chromaHeight); ++row)
        {
            std::memcpy (decoded.u + static_cast<std::size_t> (row) * decoded.strideU,
                         image->planes[1] + static_cast<std::size_t> (row) * image->stride[1],
                         chromaWidth);
            std::memcpy (decoded.v + static_cast<std::size_t> (row) * decoded.strideV,
                         image->planes[2] + static_cast<std::size_t> (row) * image->stride[2],
                         chromaWidth);
        }
        return Vp8CodecStatus::ok();
    }

    return Vp8CodecStatus::failure (Vp8CodecError::decodeNoOutput,
                                    "libvpx accepted the frame but produced no image.");
#else
    juce::ignoreUnused (frame, decoded);
    return Vp8CodecStatus::failure (Vp8CodecError::notCompiled);
#endif
}

} // namespace ninjam
