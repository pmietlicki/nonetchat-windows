#include "monitor_aac_inspector.h"
#include "monitor_media_stream.h"

#include <mfapi.h>
#include <mferror.h>
#include <propvarutil.h>

#include <algorithm>
#include <limits>
#include <mutex>
#include <utility>

namespace nonet {
namespace {
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;

// Media Foundation provides the asynchronous byte stream over this read-only
// IStream. Each clone has a cursor, and shares the original pinned source.
class PrefixStream final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IStream> {
 public:
  struct Source {
    Source(IMFByteStream* stream, fmp4::AudioPrefix prefix,
           std::function<bool()> current)
        : stream(stream), prefix(prefix), current(std::move(current)) {}
    const ComPtr<IMFByteStream> stream;
    const fmp4::AudioPrefix prefix;
    const std::function<bool()> current;
    std::mutex mutex;
  };

  explicit PrefixStream(std::shared_ptr<Source> source, QWORD position = 0)
      : source_(std::move(source)), position_(position) {}

  STDMETHODIMP Read(void* data, ULONG count, ULONG* actual) override {
    if (actual) *actual = 0;
    if (count && !data) return STG_E_INVALIDPOINTER;
    return Locked([&]() -> HRESULT {
      const auto bytes = static_cast<ULONG>(
          (std::min)(QWORD(count), source_->prefix.bytes - position_));
      if (!bytes) return count ? S_FALSE : S_OK;
      auto hr = source_->stream->SetCurrentPosition(position_);
      ULONG received = 0;
      auto* output = static_cast<BYTE*>(data);
      if (SUCCEEDED(hr)) hr = source_->stream->Read(output, bytes, &received);
      if (FAILED(hr)) return hr;
      if (received != bytes) return STG_E_READFAULT;
      source_->prefix.ApplyDuration(position_, output, received);
      position_ += received;
      if (actual) *actual = received;
      return received == count ? S_OK : S_FALSE;
    });
  }

  STDMETHODIMP Seek(LARGE_INTEGER delta, DWORD origin,
                    ULARGE_INTEGER* position) override {
    return Locked([&]() -> HRESULT {
      LONGLONG base = 0;
      if (origin == STREAM_SEEK_CUR) base = static_cast<LONGLONG>(position_);
      else if (origin == STREAM_SEEK_END)
        base = static_cast<LONGLONG>(source_->prefix.bytes);
      else if (origin != STREAM_SEEK_SET) return STG_E_INVALIDFUNCTION;
      const auto length = static_cast<LONGLONG>(source_->prefix.bytes);
      if (delta.QuadPart < -base || delta.QuadPart > length - base)
        return STG_E_INVALIDFUNCTION;
      position_ = static_cast<QWORD>(base + delta.QuadPart);
      if (position) position->QuadPart = position_;
      return S_OK;
    });
  }

  STDMETHODIMP Stat(STATSTG* stat, DWORD flags) override {
    if (!stat) return STG_E_INVALIDPOINTER;
    if (flags != STATFLAG_DEFAULT && flags != STATFLAG_NONAME)
      return STG_E_INVALIDFLAG;
    *stat = {};
    stat->type = STGTY_STREAM;
    stat->cbSize.QuadPart = source_->prefix.bytes;
    stat->grfMode = STGM_READ;
    return S_OK;
  }

  STDMETHODIMP Clone(IStream** stream) override {
    if (!stream) return STG_E_INVALIDPOINTER;
    *stream = nullptr;
    return Locked([&]() -> HRESULT {
      auto clone = Make<PrefixStream>(source_, position_);
      if (!clone) return E_OUTOFMEMORY;
      *stream = clone.Detach();
      return S_OK;
    });
  }

  STDMETHODIMP Write(const void*, ULONG, ULONG*) override {
    return STG_E_ACCESSDENIED;
  }
  STDMETHODIMP SetSize(ULARGE_INTEGER) override { return STG_E_ACCESSDENIED; }
  STDMETHODIMP CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*,
                       ULARGE_INTEGER*) override { return E_NOTIMPL; }
  STDMETHODIMP Commit(DWORD) override { return STG_E_ACCESSDENIED; }
  STDMETHODIMP Revert() override { return STG_E_INVALIDFUNCTION; }
  STDMETHODIMP LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
    return STG_E_INVALIDFUNCTION;
  }
  STDMETHODIMP UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
    return STG_E_INVALIDFUNCTION;
  }

 private:
  template <typename Call>
  HRESULT Locked(Call&& call) noexcept {
    try {
      std::lock_guard<std::mutex> lock(source_->mutex);
      return source_->current() ? call() : STG_E_REVERTED;
    } catch (...) {
      return E_FAIL;
    }
  }

  const std::shared_ptr<Source> source_;
  QWORD position_;
};

HRESULT Scan(IMFSourceReader* reader, MonitorAacMetadata* media,
             const std::function<bool()>& current) {
  ComPtr<IMFMediaType> type;
  HRESULT hr = reader->GetNativeMediaType(0, 0, &type);
  if (FAILED(hr)) return hr;
  if (!type) return E_UNEXPECTED;
  GUID major{}, subtype{};
  hr = type->GetGUID(MF_MT_MAJOR_TYPE, &major);
  if (SUCCEEDED(hr)) hr = type->GetGUID(MF_MT_SUBTYPE, &subtype);
  if (FAILED(hr)) return hr;
  if (major != MFMediaType_Audio || subtype != MFAudioFormat_AAC) return MF_E_INVALIDMEDIATYPE;
  ComPtr<IMFMediaType> other;
  // A success, or any error other than "no such stream", cannot prove one track.
  if (reader->GetNativeMediaType(1, 0, &other) != MF_E_INVALIDSTREAMNUMBER) return MF_E_INVALIDMEDIATYPE;
  hr = type->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &media->rate);
  if (SUCCEEDED(hr)) hr = type->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &media->channels);
  if (FAILED(hr)) return hr;
  if (!media->rate || !media->channels) return MF_E_INVALIDMEDIATYPE;
  PROPVARIANT duration;
  PropVariantInit(&duration);
  hr = reader->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE),
                                       MF_PD_DURATION, &duration);
  const bool valid_duration = SUCCEEDED(hr) && duration.vt == VT_UI8 && duration.uhVal.QuadPart > 0 &&
      duration.uhVal.QuadPart <= static_cast<ULONGLONG>(std::numeric_limits<LONGLONG>::max());
  if (valid_duration) media->duration_us = static_cast<LONGLONG>(duration.uhVal.QuadPart) / 10;
  const auto clear = PropVariantClear(&duration);
  if (FAILED(hr)) return hr;
  if (FAILED(clear)) return clear;
  if (!valid_duration || media->duration_us <= 0) return MF_E_INVALID_FILE_FORMAT;
  hr = reader->SetCurrentMediaType(0, nullptr, type.Get());
  if (FAILED(hr)) return hr;
  bool first = true, second = false;
  LONGLONG previous = 0;
  while (true) {
    if (current && !current()) return E_ABORT;
    ComPtr<IMFSample> sample;
    DWORD flags = 0, stream_index = 0;
    LONGLONG timestamp = 0;
    hr = reader->ReadSample(0, 0, &stream_index, &flags, &timestamp, &sample);
    if (FAILED(hr)) return hr;
    if (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_NEWSTREAM |
                 MF_SOURCE_READERF_NATIVEMEDIATYPECHANGED | MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)) {
      return MF_E_INVALID_FILE_FORMAT;
    }
    // Native compressed packets only, no unbounded PCM buffer or full decode.
    // Reject a non-progressing response instead of spinning on absent samples.
    if (!sample && (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
    if (!sample || stream_index != 0) return MF_E_INVALID_FILE_FORMAT;
    DWORD bytes = 0;
    hr = sample->GetTotalLength(&bytes);
    if (FAILED(hr)) return hr;
    if (!bytes || (!first && timestamp <= previous)) return MF_E_INVALID_FILE_FORMAT;
    const auto us = timestamp / 10;  // Negative AAC priming PTS is legitimate.
    if (first) media->first_sample_us = us;
    else if (!second) { media->second_sample_us = us; second = true; }
    media->end_sample_us = us;
    previous = timestamp;
    first = false;
    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
  }
  if (!second || media->second_sample_us <= media->first_sample_us ||
      media->end_sample_us < media->second_sample_us) return MF_E_INVALID_FILE_FORMAT;
  return S_OK;
}
}  // namespace

struct MonitorAacInspector::Impl {
  explicit Impl(Factory value) : factory(std::move(value)), thread(GetCurrentThreadId()) {}
  Factory factory;
  const DWORD thread;
  ComPtr<IMFByteStream> stream;
  ComPtr<IMFSourceReader> reader;
  MonitorAacMetadata media;
  bool attempted = false, closing = false;
  HRESULT status = MF_E_INVALIDREQUEST;
  bool OnThread() const noexcept { return GetCurrentThreadId() == thread; }
};

MonitorAacInspector::MonitorAacInspector(Factory factory)
    : impl_(std::make_unique<Impl>(std::move(factory))) {}
MonitorAacInspector::~MonitorAacInspector() = default;

HRESULT MonitorAacInspector::Inspect(IMFByteStream* owned_stream,
                                     const fmp4::AudioPrefix* prefix,
                                     std::function<bool()> current) noexcept {
  auto& self = *impl_;
  if (!self.OnThread()) return RPC_E_WRONG_THREAD;
  if (self.attempted || self.closing) return MF_E_INVALIDREQUEST;
  self.attempted = true;
  if (!owned_stream) return self.status = E_INVALIDARG;
  try {
    if (prefix) {
      if (!current || !current() || !prefix->bytes ||
          prefix->bytes > fmp4::AudioAdmission::max_bytes ||
          prefix->duration.offset > prefix->bytes ||
          (prefix->duration.width != 4 && prefix->duration.width != 8) ||
          prefix->duration.width > prefix->bytes - prefix->duration.offset)
        return self.status = E_INVALIDARG;
      auto source = std::make_shared<PrefixStream::Source>(owned_stream, *prefix,
                                                          current);
      auto view = Make<PrefixStream>(std::move(source));
      if (!view) return self.status = E_OUTOFMEMORY;
      const auto hr = MFCreateMFByteStreamOnStream(view.Get(), &self.stream);
      if (FAILED(hr)) return self.status = hr;
    } else {
      self.stream = owned_stream;
    }
    if (!self.stream) return self.status = E_UNEXPECTED;
    auto checked = Make<ConfirmedMonitorByteStream>(self.stream.Get());
    if (!checked) return self.status = E_OUTOFMEMORY;
    self.stream = checked;
    QWORD bytes = 0;
    auto hr = self.stream->GetLength(&bytes);
    if (FAILED(hr)) return self.status = hr;
    if (!bytes || bytes > static_cast<QWORD>(std::numeric_limits<LONGLONG>::max())) {
      return self.status = MF_E_INVALID_FILE_FORMAT;
    }
    ComPtr<IMFAttributes> attributes;
    hr = MFCreateAttributes(&attributes, 1);
    if (SUCCEEDED(hr)) hr = attributes->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, TRUE);
    if (SUCCEEDED(hr)) hr = self.factory ? self.factory(self.stream.Get(), attributes.Get(), &self.reader) :
        MFCreateSourceReaderFromByteStream(self.stream.Get(), attributes.Get(), &self.reader);
    if (FAILED(hr)) return self.status = hr;
    if (!self.reader) return self.status = E_UNEXPECTED;
    hr = Scan(self.reader.Get(), &self.media, current);
    if (FAILED(hr)) return self.status = hr;
    QWORD after = 0;
    hr = self.stream->GetLength(&after);
    if (FAILED(hr)) return self.status = hr;
    if (after != bytes) return self.status = MF_E_INVALID_FILE_FORMAT;
    self.media.bytes = bytes;
    return self.status = S_OK;
  } catch (...) { return self.status = E_FAIL; }
}

MonitorAacInspectedClose MonitorAacInspector::Close() noexcept {
  auto& self = *impl_;
  if (!self.OnThread()) return {false, S_OK, RPC_E_WRONG_THREAD, std::nullopt};
  self.closing = true;
  try {
    // Synchronous reading has returned; release the parser before its stream.
    self.reader.Reset();
    const auto status = self.stream ? self.stream->Close() : S_OK;
    if (status != S_OK) return {false, self.status, status, std::nullopt};
    self.stream.Reset();
    return {true, self.status, S_OK, self.status == S_OK ? std::optional{self.media} : std::nullopt};
  } catch (...) { return {false, self.status, E_FAIL, std::nullopt}; }
}
}  // namespace nonet
