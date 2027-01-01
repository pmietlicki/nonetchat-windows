#ifndef NONET_WINDOWS_VOICE_MEMO_INPUT_H_
#define NONET_WINDOWS_VOICE_MEMO_INPUT_H_

#include <windows.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <functional>
#include <memory>

namespace nonet {

class LocalPcmQueue;

// One input attached on the capture worker's COM apartment. The writer owns
// its queue across pauses. A replacement input requires Close == S_OK from
// this turn. Retire can also be called while Read waits on the worker.
class VoiceMemoInput final {
 public:
  using ReaderFactory = std::function<HRESULT(IMFAttributes*, IMFSourceReader**)>;
  explicit VoiceMemoInput(LocalPcmQueue&, ReaderFactory = {});
  ~VoiceMemoInput();
  VoiceMemoInput(const VoiceMemoInput&) = delete;
  VoiceMemoInput& operator=(const VoiceMemoInput&) = delete;

  HRESULT Open() noexcept;
  // S_OK admits a PCM block, S_FALSE withdraws the source, and a failure
  // reports the original read error. The caller still owes this input Close.
  HRESULT Read() noexcept;
  void Retire() noexcept;
  int peak() const noexcept;
  HRESULT Close() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
