// SPDX-License-Identifier: Apache-2.0
// A video file with known contents, written by the platform's own encoder,
// Media Foundation's or AVFoundation's -- for modules_test.cpp, which decodes
// it and checks what it gets, and fuzz_modules.cpp, which mutates it. Windows
// and macOS; test code, not SDK code (the SDK decodes and never encodes).
//
// One second, 160x120 at 30 fps, H.264, with an AAC soundtrack of a 440 Hz
// sine at half scale. Each frame: the top quarter white on its left half and
// black on its right, the bottom quarter black, and the middle band RED for
// frames 0-9, GREEN for 10-19, BLUE for 20-29. A decoder that flips the
// picture in either axis moves the white corner; one that loses or repeats
// frames changes the count or a colour.
//
// 120 rows is not a multiple of 16 on purpose: H.264 codes 128 and crops, so
// a reader that ignores the display aperture shows eight rows of padding.
#pragma once

#if defined(_WIN32) || defined(__APPLE__)

#include <sonore/gfx/video.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace video_fixture {

constexpr int kWidth = 160, kHeight = 120, kFrames = 30, kFps = 30, kAudioRate = 48000;

/** 0 red, 1 green, 2 blue: the middle band's colour in frame `i`. */
inline int bandColour(int i) { return i < 10 ? 0 : (i < 20 ? 1 : 2); }

/** One pixel of frame `i`, as B, G, R, X. */
inline void pixelOf(int i, int x, int y, uint8_t* p) {
  const int band = bandColour(i);
  uint8_t r = 0, g = 0, b = 0;
  if (y < kHeight / 4) {
    if (x < kWidth / 2) r = g = b = 255;
  } else if (y < kHeight * 3 / 4) {
    r = band == 0 ? 255 : 0;
    g = band == 1 ? 255 : 0;
    b = band == 2 ? 255 : 0;
  }
  p[0] = b;
  p[1] = g;
  p[2] = r;
  p[3] = 255;
}
/** Sample `n` of the soundtrack, on both channels. */
inline int16_t sampleOf(int n) {
  return (int16_t) std::lround(0.5 * 32767.0 * std::sin(2.0 * 3.14159265358979323846 * 440.0 * n / kAudioRate));
}

#if defined(_WIN32)
inline bool write(const std::string& path, std::string& why) {
  using sonore::gfx::detail::mf::Ref;
  using sonore::gfx::detail::mf::hresultMessage;
  Ref<IMFAttributes> attributes;
  MFCreateAttributes(attributes.put(), 1);
  attributes->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
  Ref<IMFSinkWriter> writer;
  HRESULT hr = MFCreateSinkWriterFromURL(sonore::pathio::widen(path.c_str()).c_str(), nullptr, attributes.get(),
                                         writer.put());
  if (FAILED(hr)) return why = hresultMessage("no sink writer", hr), false;

  Ref<IMFMediaType> videoOut, videoIn, audioOut, audioIn;
  MFCreateMediaType(videoOut.put());
  videoOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  videoOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
  videoOut->SetUINT32(MF_MT_AVG_BITRATE, 4000000);
  videoOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  MFSetAttributeSize(videoOut.get(), MF_MT_FRAME_SIZE, kWidth, kHeight);
  MFSetAttributeRatio(videoOut.get(), MF_MT_FRAME_RATE, kFps, 1);
  MFSetAttributeRatio(videoOut.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  DWORD videoStream = 0;
  hr = writer->AddStream(videoOut.get(), &videoStream);
  if (FAILED(hr)) return why = hresultMessage("no H.264 stream", hr), false;
  MFCreateMediaType(videoIn.put());
  videoIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  videoIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
  videoIn->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  // Positive: top-down, STATED, so the round trip cannot pass by two
  // conventions cancelling out.
  videoIn->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32) (kWidth * 4));
  MFSetAttributeSize(videoIn.get(), MF_MT_FRAME_SIZE, kWidth, kHeight);
  MFSetAttributeRatio(videoIn.get(), MF_MT_FRAME_RATE, kFps, 1);
  MFSetAttributeRatio(videoIn.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
  hr = writer->SetInputMediaType(videoStream, videoIn.get(), nullptr);
  if (FAILED(hr)) return why = hresultMessage("RGB32 input refused", hr), false;

  MFCreateMediaType(audioOut.put());
  audioOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
  audioOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
  audioOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
  audioOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
  audioOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
  audioOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);
  DWORD audioStream = 0;
  hr = writer->AddStream(audioOut.get(), &audioStream);
  if (FAILED(hr)) return why = hresultMessage("no AAC stream", hr), false;
  MFCreateMediaType(audioIn.put());
  audioIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
  audioIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
  audioIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
  audioIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
  audioIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
  audioIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
  audioIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kAudioRate * 4);
  hr = writer->SetInputMediaType(audioStream, audioIn.get(), nullptr);
  if (FAILED(hr)) return why = hresultMessage("PCM input refused", hr), false;

  hr = writer->BeginWriting();
  if (FAILED(hr)) return why = hresultMessage("BeginWriting", hr), false;

  const LONGLONG frameTime = 10000000LL / kFps;
  const int audioPerFrame = kAudioRate / kFps;
  for (int i = 0; i < kFrames; ++i) {
    Ref<IMFMediaBuffer> buffer;
    MFCreateMemoryBuffer((DWORD) (kWidth * kHeight * 4), buffer.put());
    BYTE* data = nullptr;
    buffer->Lock(&data, nullptr, nullptr);
    for (int y = 0; y < kHeight; ++y)
      for (int x = 0; x < kWidth; ++x) pixelOf(i, x, y, data + ((size_t) y * kWidth + (size_t) x) * 4);
    buffer->Unlock();
    buffer->SetCurrentLength((DWORD) (kWidth * kHeight * 4));
    Ref<IMFSample> sample;
    MFCreateSample(sample.put());
    sample->AddBuffer(buffer.get());
    sample->SetSampleTime(i * frameTime);
    sample->SetSampleDuration(frameTime);
    hr = writer->WriteSample(videoStream, sample.get());
    if (FAILED(hr)) return why = hresultMessage("WriteSample (video)", hr), false;

    Ref<IMFMediaBuffer> abuf;
    MFCreateMemoryBuffer((DWORD) (audioPerFrame * 4), abuf.put());
    BYTE* adata = nullptr;
    abuf->Lock(&adata, nullptr, nullptr);
    int16_t* pcm = (int16_t*) adata;
    for (int n = 0; n < audioPerFrame; ++n) pcm[n * 2] = pcm[n * 2 + 1] = sampleOf(i * audioPerFrame + n);
    abuf->Unlock();
    abuf->SetCurrentLength((DWORD) (audioPerFrame * 4));
    Ref<IMFSample> asample;
    MFCreateSample(asample.put());
    asample->AddBuffer(abuf.get());
    asample->SetSampleTime(i * frameTime);
    asample->SetSampleDuration(frameTime);
    hr = writer->WriteSample(audioStream, asample.get());
    if (FAILED(hr)) return why = hresultMessage("WriteSample (audio)", hr), false;
  }
  hr = writer->Finalize();
  if (FAILED(hr)) return why = hresultMessage("Finalize", hr), false;
  return true;
}
#else
/** `pixelAspect` over one: pixels to be shown that many times as wide as they
 *  are high, as in an anamorphic film. */
inline bool write(const std::string& path, std::string& why, int pixelAspect = 1) {
  using namespace sonore::gfx::detail::avf;
  const Pool pool;
  void* const av = dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_LAZY);
  void* const cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY);
  void* const cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_LAZY);
  if (!api().ok || !av || !cm || !cv) return why = "AVFoundation is not available", false;
  const auto name = [&](const char* constant) { return readConstant(av, constant); };
  const auto dictionary = [](std::initializer_list<std::pair<id, id>> pairs) {
    std::vector<id> keys, values;
    for (const auto& p : pairs) {
      if (!p.first || !p.second) continue;
      keys.push_back(p.first);
      values.push_back(p.second);
    }
    return nsDictionary(values.data(), keys.data(), (unsigned long) keys.size());
  };
  const auto errorOf = [](id object) {
    id e = object ? send<id>(object, "error") : nil;
    return e ? fromNSString(send<id>(e, "localizedDescription")) : std::string("no reason given");
  };

  sonore::pathio::remove(path.c_str()); // AVAssetWriter will not write over one
  id url = send<id>(classNamed("NSURL"), "fileURLWithPath:", nsString(path));
  id writer = send<id>(send<id>(classNamed("AVAssetWriter"), "alloc"), "initWithURL:fileType:error:", url,
                       name("AVFileTypeMPEG4"), (id*) nullptr);
  if (!writer) return why = "no AVAssetWriter", false;
  id aspect = pixelAspect > 1
                  ? dictionary({{name("AVVideoPixelAspectRatioHorizontalSpacingKey"), nsNumberUnsigned((unsigned) pixelAspect)},
                                {name("AVVideoPixelAspectRatioVerticalSpacingKey"), nsNumberUnsigned(1)}})
                  : nil;
  id video = send<id>(classNamed("AVAssetWriterInput"), "assetWriterInputWithMediaType:outputSettings:",
                      api().mediaTypeVideo,
                      dictionary({{name("AVVideoCodecKey"), nsString("avc1")},
                                  {name("AVVideoWidthKey"), nsNumberUnsigned(kWidth)},
                                  {name("AVVideoHeightKey"), nsNumberUnsigned(kHeight)},
                                  {name("AVVideoPixelAspectRatioKey"), aspect},
                                  {name("AVVideoCompressionPropertiesKey"),
                                   dictionary({{name("AVVideoAverageBitRateKey"), nsNumberUnsigned(4000000)}})}}));
  id audio = send<id>(classNamed("AVAssetWriterInput"), "assetWriterInputWithMediaType:outputSettings:",
                      api().mediaTypeAudio,
                      dictionary({{api().formatIdKey, nsNumberUnsigned(0x61616320u)}, // 'aac '
                                  {api().sampleRateKey, nsNumberDouble(kAudioRate)},
                                  {api().channelsKey, nsNumberUnsigned(2)},
                                  {name("AVEncoderBitRateKey"), nsNumberUnsigned(128000)}}));
  id adaptor = send<id>(classNamed("AVAssetWriterInputPixelBufferAdaptor"),
                        "assetWriterInputPixelBufferAdaptorWithAssetWriterInput:sourcePixelBufferAttributes:", video,
                        (id) nil);
  send<void>(writer, "addInput:", video);
  send<void>(writer, "addInput:", audio);
  if (!send<BOOL>(writer, "startWriting")) return why = "startWriting: " + errorOf(writer), false;
  send<void>(writer, "startSessionAtSourceTime:", timeZero());

  const auto createPixels = (int32_t(*)(void*, size_t, size_t, uint32_t, void*, void**)) dlsym(cv, "CVPixelBufferCreate");
  struct Asbd {
    double rate;
    uint32_t id, flags, bytesPerPacket, framesPerPacket, bytesPerFrame, channels, bits, reserved;
  };
  const auto createFormat = (int32_t(*)(void*, const Asbd*, size_t, const void*, size_t, const void*, void*, void**)) dlsym(
      cm, "CMAudioFormatDescriptionCreate");
  const auto createBlock = (int32_t(*)(void*, void*, size_t, void*, const void*, size_t, size_t, uint32_t, void**)) dlsym(
      cm, "CMBlockBufferCreateWithMemoryBlock");
  const auto fillBlock = (int32_t(*)(const void*, void*, size_t, size_t)) dlsym(cm, "CMBlockBufferReplaceDataBytes");
  const auto createSamples = (int32_t(*)(void*, void*, void*, long, MediaTime, const void*, void**)) dlsym(
      cm, "CMAudioSampleBufferCreateReadyWithPacketDescriptions");
  if (!createPixels || !createFormat || !createBlock || !fillBlock || !createSamples)
    return why = "a CoreMedia function is missing", false;
  const Asbd pcm{(double) kAudioRate, 0x6C70636Du, 4u | 8u, 4, 1, 4, 2, 16, 0}; // signed, packed
  void* format = nullptr;
  createFormat(nullptr, &pcm, 0, nullptr, 0, nullptr, nullptr, &format);

  const auto ready = [](id input) {
    for (int i = 0; i < 5000 && !send<BOOL>(input, "isReadyForMoreMediaData"); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return (bool) send<BOOL>(input, "isReadyForMoreMediaData");
  };
  const int audioPerFrame = kAudioRate / kFps;
  bool ok = true;
  for (int i = 0; ok && i < kFrames; ++i) {
    void* pixels = nullptr;
    createPixels(nullptr, kWidth, kHeight, 0x42475241u, nullptr, &pixels);
    api().CVPixelBufferLockBaseAddress(pixels, 0);
    uint8_t* data = (uint8_t*) api().CVPixelBufferGetBaseAddress(pixels);
    const size_t pitch = api().CVPixelBufferGetBytesPerRow(pixels);
    for (int y = 0; y < kHeight; ++y)
      for (int x = 0; x < kWidth; ++x) pixelOf(i, x, y, data + (size_t) y * pitch + (size_t) x * 4);
    api().CVPixelBufferUnlockBaseAddress(pixels, 0);
    ok = ready(video) && send<BOOL>(adaptor, "appendPixelBuffer:withPresentationTime:", pixels,
                                    MediaTime{i, kFps, 1u, 0});
    api().CFRelease(pixels);

    std::vector<int16_t> sound((size_t) audioPerFrame * 2);
    for (int n = 0; n < audioPerFrame; ++n) sound[(size_t) n * 2] = sound[(size_t) n * 2 + 1] = sampleOf(i * audioPerFrame + n);
    void *block = nullptr, *samples = nullptr;
    const size_t bytes = sound.size() * 2;
    createBlock(nullptr, nullptr, bytes, nullptr, nullptr, 0, bytes, 1u /* assure memory now */, &block);
    fillBlock(sound.data(), block, 0, bytes);
    createSamples(nullptr, block, format, audioPerFrame, MediaTime{i * audioPerFrame, kAudioRate, 1u, 0}, nullptr, &samples);
    ok = ok && samples && ready(audio) && send<BOOL>(audio, "appendSampleBuffer:", samples);
    if (samples) api().CFRelease(samples);
    if (block) api().CFRelease(block);
  }
  if (format) api().CFRelease(format);
  send<void>(video, "markAsFinished");
  send<void>(audio, "markAsFinished");
  if (ok) ok = send<BOOL>(writer, "finishWriting");
  if (!ok) why = "writing: " + errorOf(writer);
  nsRelease(writer);
  return ok;
}
#endif

} // namespace video_fixture

#endif // _WIN32 or __APPLE__
