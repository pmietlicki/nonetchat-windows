#include "voice_memo_input.h"

#include <mfapi.h>
#include <mferror.h>
#include <mmdeviceapi.h>
#include <wrl.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

#include "local_pcm_queue.h"

namespace nonet {
namespace {
using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

constexpr DWORD kAudioStream = 0;
constexpr UINT32 kSampleRate = 44100;
constexpr UINT32 kChannels = 1;
constexpr UINT32 kBits = 16;
constexpr UINT32 kBlockAlign = kChannels * sizeof(std::int16_t);
// The same one-second PCM bound as LocalPcmQueue, before allocating a
// contiguous Media Foundation buffer.
constexpr DWORD kMaxSampleBytes = kSampleRate * kBlockAlign;

HRESULT OpenFormat(IMFSourceReader* reader) {
  ComPtr<IMFMediaType> format;
  auto hr = MFCreateMediaType(&format);
  if (SUCCEEDED(hr)) hr = format->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
  if (SUCCEEDED(hr)) hr = format->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
  if (SUCCEEDED(hr))
    hr = format->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kSampleRate);
  if (SUCCEEDED(hr)) hr = format->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kChannels);
  if (SUCCEEDED(hr)) hr = format->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kBits);
  if (SUCCEEDED(hr)) hr = format->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kBlockAlign);
  if (SUCCEEDED(hr))
    hr = format->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kMaxSampleBytes);
  if (SUCCEEDED(hr))
    hr = reader->SetStreamSelection(
        static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
  if (SUCCEEDED(hr)) hr = reader->SetStreamSelection(kAudioStream, TRUE);
  if (SUCCEEDED(hr)) hr = reader->SetCurrentMediaType(kAudioStream, nullptr, format.Get());
  if (FAILED(hr)) return hr;
  ComPtr<IMFMediaType> negotiated;
  hr = reader->GetCurrentMediaType(kAudioStream, &negotiated);
  if (FAILED(hr)) return hr;
  GUID major{}, subtype{};
  UINT32 rate = 0, channels = 0, bits = 0, alignment = 0;
  if (FAILED(negotiated->GetGUID(MF_MT_MAJOR_TYPE, &major)) ||
      FAILED(negotiated->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
      FAILED(negotiated->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate)) ||
      FAILED(negotiated->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels)) ||
      FAILED(negotiated->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits)) ||
      FAILED(negotiated->GetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, &alignment)) ||
      major != MFMediaType_Audio || subtype != MFAudioFormat_PCM ||
      rate != kSampleRate || channels != kChannels || bits != kBits ||
      alignment != kBlockAlign)
    return MF_E_INVALIDMEDIATYPE;
  return S_OK;
}

HRESULT DefaultEndpoint(IMMDeviceEnumerator* enumerator, std::wstring& endpoint) {
  ComPtr<IMMDevice> device;
  auto hr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device);
  if (FAILED(hr)) return hr;
  LPWSTR name = nullptr;
  hr = device->GetId(&name);
  const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(name, CoTaskMemFree);
  if (FAILED(hr)) return hr;
  if (!name || !*name) return E_UNEXPECTED;
  endpoint = name;
  return S_OK;
}

class InputCallback final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
                          IMFSourceReaderCallback, IMMNotificationClient> {
 public:
  explicit InputCallback(LocalPcmQueue& queue) : queue_(queue) {}
  ~InputCallback() {
    for (const auto handle : {retired_, sample_, flushed_})
      if (handle) CloseHandle(handle);
  }

  bool ready() const noexcept { return retired_ && sample_ && flushed_; }
  HRESULT status() const noexcept { return status_.load(); }
  int peak() const noexcept { return status() == S_OK ? peak_.load() : 0; }
  void Retire(HRESULT reason = S_FALSE) noexcept {
    HRESULT active = S_OK;
    status_.compare_exchange_strong(active, reason);
    if (retired_) SetEvent(retired_);
  }

  // The endpoint is immutable before registration. Device notifications take
  // no file or PCM lock and do not call back into the device enumerator.
  void SetEndpoint(std::wstring endpoint) { endpoint_ = std::move(endpoint); }

  HRESULT WaitRead(bool& gap) noexcept {
    const HANDLE handles[] = {retired_, sample_};
    const auto event = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
    gap = event == WAIT_OBJECT_0 + 1 && gap_.load();
    return event == WAIT_OBJECT_0 || event == WAIT_OBJECT_0 + 1
               ? status()
               : E_FAIL;
  }

  HRESULT Drain() noexcept {
    if (WaitForSingleObject(flushed_, INFINITE) != WAIT_OBJECT_0) return E_FAIL;
    // A callback already inside native buffer access can precede retirement.
    // Leave its queue alive until it has left the original admission.
    try {
      const std::lock_guard<std::mutex> held(sample_mutex_);
      return S_OK;
    } catch (...) {
      return E_FAIL;
    }
  }

  STDMETHODIMP OnReadSample(HRESULT hr, DWORD stream, DWORD flags, LONGLONG,
                           IMFSample* sample) override {
    try {
      std::lock_guard<std::mutex> held(sample_mutex_);
      if (status() != S_OK) return S_OK;
      if (FAILED(hr)) Retire(hr);
      else if (stream != kAudioStream || (flags & MF_SOURCE_READERF_ERROR))
        Retire(E_FAIL);
      else if (flags == MF_SOURCE_READERF_STREAMTICK && !sample) {
        gap_.store(true);
        SetEvent(sample_);
      } else if (flags != 0) {
        Retire();
      } else {
        hr = CopySample(sample);
        if (hr != S_OK) Retire(hr);
        else {
          gap_.store(false);
          SetEvent(sample_);
        }
      }
    } catch (...) {
      Retire(E_FAIL);
    }
    return S_OK;
  }

  STDMETHODIMP OnFlush(DWORD stream) override {
    if (stream == kAudioStream) SetEvent(flushed_);
    return S_OK;
  }

  STDMETHODIMP OnEvent(DWORD, IMFMediaEvent* event) override {
    MediaEventType type{};
    if (event && SUCCEEDED(event->GetType(&type)) && type == MEError) Retire();
    return S_OK;
  }

  STDMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole role,
                                       LPCWSTR id) override {
    if (flow == eCapture && role == eConsole && (!id || id != endpoint_))
      Retire();
    return S_OK;
  }
  STDMETHODIMP OnDeviceRemoved(LPCWSTR id) override {
    if (id && id == endpoint_) Retire();
    return S_OK;
  }
  STDMETHODIMP OnDeviceStateChanged(LPCWSTR id, DWORD state) override {
    if (state != DEVICE_STATE_ACTIVE && id && id == endpoint_) Retire();
    return S_OK;
  }
  STDMETHODIMP OnDeviceAdded(LPCWSTR) override { return S_OK; }
  STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
    return S_OK;
  }

 private:
  HRESULT CopySample(IMFSample* sample) {
    if (!sample) return MF_E_INVALID_FILE_FORMAT;
    DWORD total = 0;
    auto hr = sample->GetTotalLength(&total);
    if (FAILED(hr)) return hr;
    if (!total || total > kMaxSampleBytes || total % kBlockAlign)
      return MF_E_INVALIDMEDIATYPE;
    ComPtr<IMFMediaBuffer> buffer;
    hr = sample->ConvertToContiguousBuffer(&buffer);
    if (FAILED(hr)) return hr;
    BYTE* bytes = nullptr;
    DWORD length = 0;
    hr = buffer->Lock(&bytes, nullptr, &length);
    if (FAILED(hr)) return hr;
    LocalPcmAdmission admitted = LocalPcmAdmission::invalid;
    int peak = 0;
    try {
      if (bytes && length == total && status() == S_OK) {
        admitted = queue_.Push(bytes, kBits, kSampleRate, kChannels, length / kBlockAlign);
        if (admitted == LocalPcmAdmission::accepted) {
          for (DWORD at = 0; at < length; at += kBlockAlign) {
            std::int16_t sample_value = 0;
            std::memcpy(&sample_value, bytes + at, sizeof(sample_value));
            peak = (std::max)(peak, std::abs(int(sample_value)));
          }
        }
      }
    } catch (...) {
      buffer->Unlock();
      throw;
    }
    hr = buffer->Unlock();
    if (FAILED(hr)) return hr;
    if (status() != S_OK || admitted == LocalPcmAdmission::retired) return S_FALSE;
    if (admitted != LocalPcmAdmission::accepted) return MF_E_NOTACCEPTING;
    peak_.store(peak);
    return S_OK;
  }

  LocalPcmQueue& queue_;
  std::wstring endpoint_;
  const HANDLE retired_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  const HANDLE sample_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  const HANDLE flushed_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  std::mutex sample_mutex_;
  std::atomic<HRESULT> status_{S_OK};
  std::atomic<int> peak_{0};
  std::atomic<bool> gap_{false};
};
}  // namespace

struct VoiceMemoInput::Impl {
  Impl(LocalPcmQueue& queue, ReaderFactory create)
      : factory(std::move(create)), callback(Make<InputCallback>(queue)) {}

  HRESULT OpenDevice(IMFAttributes* reader_config) {
    auto hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                               CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) return hr;
    std::wstring endpoint;
    hr = DefaultEndpoint(enumerator.Get(), endpoint);
    if (FAILED(hr)) return hr;
    callback->SetEndpoint(endpoint);
    hr = enumerator->RegisterEndpointNotificationCallback(callback.Get());
    if (FAILED(hr)) return hr;
    registered = true;
    std::wstring current;
    hr = DefaultEndpoint(enumerator.Get(), current);
    if (FAILED(hr)) return hr;
    if (current != endpoint || callback->status() != S_OK) return S_FALSE;

    ComPtr<IMFAttributes> config;
    hr = MFCreateAttributes(&config, 2);
    if (SUCCEEDED(hr))
      hr = config->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                           MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_AUDCAP_GUID);
    if (SUCCEEDED(hr))
      hr = config->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_AUDCAP_ENDPOINT_ID,
                             endpoint.c_str());
    if (FAILED(hr)) return hr;
    if (callback->status() != S_OK) return S_FALSE;
    hr = MFCreateDeviceSource(config.Get(), &source);
    if (FAILED(hr)) return hr;
    if (callback->status() != S_OK) return S_FALSE;
    return MFCreateSourceReaderFromMediaSource(source.Get(), reader_config, &reader);
  }

  const DWORD thread = GetCurrentThreadId();
  ReaderFactory factory;
  const ComPtr<InputCallback> callback;
  ComPtr<IMMDeviceEnumerator> enumerator;
  ComPtr<IMFMediaSource> source;
  ComPtr<IMFSourceReader> reader;
  bool attempted = false, registered = false, opened = false;
  bool requested = false, flush_sent = false, received_pcm = false;
};

VoiceMemoInput::VoiceMemoInput(LocalPcmQueue& queue, ReaderFactory factory)
    : impl_(std::make_unique<Impl>(queue, std::move(factory))) {}

VoiceMemoInput::~VoiceMemoInput() {
  Retire();
  // Best effort on the original worker. The program still owes an explicit
  // positive Close before returning the microphone or its queue.
  if (impl_->thread == GetCurrentThreadId()) Close();
}

HRESULT VoiceMemoInput::Open() noexcept {
  auto& input = *impl_;
  if (input.thread != GetCurrentThreadId()) return RPC_E_WRONG_THREAD;
  if (input.attempted) return MF_E_INVALIDREQUEST;
  input.attempted = true;
  if (!input.callback || !input.callback->ready()) return E_OUTOFMEMORY;
  if (input.callback->status() != S_OK) return input.callback->status();
  try {
    ComPtr<IMFAttributes> config;
    auto hr = MFCreateAttributes(&config, 2);
    if (SUCCEEDED(hr))
      hr = config->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK,
                              static_cast<IMFSourceReaderCallback*>(input.callback.Get()));
    if (SUCCEEDED(hr))
      hr = config->SetUINT32(MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN, TRUE);
    if (FAILED(hr)) return hr;
    hr = input.factory ? input.factory(config.Get(), &input.reader)
                       : input.OpenDevice(config.Get());
    if (hr != S_OK) return hr;
    if (!input.reader) return E_UNEXPECTED;
    hr = OpenFormat(input.reader.Get());
    if (hr != S_OK) return hr;
    const auto status = input.callback->status();
    input.opened = status == S_OK;
    return status;
  } catch (...) {
    return E_FAIL;
  }
}

HRESULT VoiceMemoInput::Read() noexcept {
  auto& input = *impl_;
  if (input.thread != GetCurrentThreadId()) return RPC_E_WRONG_THREAD;
  if (!input.opened) return MF_E_INVALIDREQUEST;
  for (;;) {
    const auto status = input.callback->status();
    if (status != S_OK) return status;
    input.requested = true;
    const auto submitted = input.reader->ReadSample(kAudioStream, 0, nullptr,
                                                     nullptr, nullptr, nullptr);
    if (submitted != S_OK) {
      input.callback->Retire(submitted);
      return input.callback->status();
    }
    bool gap = false;
    const auto read = input.callback->WaitRead(gap);
    if (read != S_OK) {
      if (FAILED(read)) input.callback->Retire(read);
      return read;
    }
    if (!gap) {
      input.received_pcm = true;
      return S_OK;
    }
    // The Windows microphone can report a stream tick before its first PCM
    // sample. No samples are admitted for that tick, and a withdrawal still
    // ends this same reader. A gap during capture retires the running input.
    if (input.received_pcm) {
      input.callback->Retire();
      return S_FALSE;
    }
  }
}

void VoiceMemoInput::Retire() noexcept {
  if (impl_->callback) impl_->callback->Retire();
}

int VoiceMemoInput::peak() const noexcept {
  return impl_->callback ? impl_->callback->peak() : 0;
}

HRESULT VoiceMemoInput::Close() noexcept {
  auto& input = *impl_;
  if (input.thread != GetCurrentThreadId()) return RPC_E_WRONG_THREAD;
  Retire();
  input.opened = false;
  if (input.reader && input.requested) {
    if (!input.flush_sent) {
      const auto hr = input.reader->Flush(kAudioStream);
      if (hr != S_OK) return hr;
      input.flush_sent = true;
    }
    const auto hr = input.callback->Drain();
    if (hr != S_OK) return hr;
  }
  input.reader.Reset();
  if (input.source) {
    const auto hr = input.source->Shutdown();
    if (hr != S_OK && hr != MF_E_SHUTDOWN) return hr;
    input.source.Reset();
  }
  if (input.registered) {
    const auto hr = input.enumerator->UnregisterEndpointNotificationCallback(
        input.callback.Get());
    if (hr != S_OK) return hr;
    input.registered = false;
  }
  input.enumerator.Reset();
  return S_OK;
}
}  // namespace nonet
