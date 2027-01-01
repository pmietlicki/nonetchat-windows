#ifndef NONET_WINDOWS_VOICE_MEMO_TAKE_H_
#define NONET_WINDOWS_VOICE_MEMO_TAKE_H_

#include <functional>
#include <memory>
#include <string>

#include "monitor_recording_file.h"
#include "voice_memo_input.h"

namespace nonet {

// One file worker for the whole memo. Each admitted input has a separate
// worker and must positively close before the same queue can accept a new one.
class VoiceMemoTake final {
 public:
  enum class Stage { preparing, ready, attaching, recording, pausing, paused,
                     stopping, closed };
  struct State {
    Stage stage = Stage::preparing;
    bool input_opened = false, interrupted = false, cleanup_failed = false;
    bool valid = false, limited = false, failed = false;
    std::uint64_t bytes = 0;
    int peak = 0;
  };

  VoiceMemoTake(std::wstring support, std::wstring path, std::string file,
                std::unique_ptr<MonitorRecordingMemoLoan>,
                std::function<void()> changed,
                VoiceMemoInput::ReaderFactory = {});
  ~VoiceMemoTake();
  VoiceMemoTake(const VoiceMemoTake&) = delete;
  VoiceMemoTake& operator=(const VoiceMemoTake&) = delete;

  bool StartWriter();
  bool AttachInput(std::function<bool()> canOpen);
  bool Pause();
  void Stop();
  State Snapshot() const;

 private:
  struct Work;
  std::shared_ptr<Work> work_;
};

}  // namespace nonet
#endif
