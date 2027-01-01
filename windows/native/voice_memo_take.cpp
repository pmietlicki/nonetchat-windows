#include "voice_memo_take.h"

#include <mferror.h>

#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

#include "monitor_pcm_pump.h"

namespace nonet {

struct VoiceMemoTake::Work : std::enable_shared_from_this<Work> {
  Work(std::wstring support, std::wstring path, std::string file,
       std::unique_ptr<MonitorRecordingMemoLoan> loan,
       std::function<void()> changed, VoiceMemoInput::ReaderFactory factory)
      : support(std::move(support)), path(std::move(path)), file_id(std::move(file)),
        loan(std::move(loan)), changed(std::move(changed)), factory(std::move(factory)) {}

  void Pulse() noexcept {
    try { if (changed) changed(); } catch (...) {}
  }

  void StopLocked() {
    if (state.stage == Stage::closed) return;
    state.stage = Stage::stopping;
    if (input) input->Retire();
    if (!input_busy) queue.Seal();
    ++retry;
    wake.notify_all();
  }

  bool StartWriter() {
    std::lock_guard<std::mutex> held(mutex);
    if (writer_started || !loan || state.stage != Stage::preparing) return false;
    try {
      std::thread([self = shared_from_this()] { self->RunWriter(); }).detach();
    } catch (...) {
      return false;
    }
    writer_started = true;
    return true;
  }

  bool AttachInput(std::function<bool()> can_open) {
    std::lock_guard<std::mutex> held(mutex);
    const auto prior = state.stage;
    if (!can_open || input_busy || (prior != Stage::ready && prior != Stage::paused))
      return false;
    state.stage = Stage::attaching;
    state.input_opened = false;
    state.interrupted = false;
    input_busy = true;
    try {
      std::thread([self = shared_from_this(), can_open = std::move(can_open)] {
        self->RunInput(can_open);
      }).detach();
    } catch (...) {
      input_busy = false;
      state.stage = prior;
      return false;
    }
    return true;
  }

  bool Pause() {
    std::lock_guard<std::mutex> held(mutex);
    if (state.stage == Stage::paused) return true;
    if (state.stage != Stage::recording && state.stage != Stage::pausing)
      return false;
    state.stage = Stage::pausing;
    if (input) input->Retire();
    ++retry;
    wake.notify_all();
    return true;
  }

  void Stop() {
    {
      std::lock_guard<std::mutex> held(mutex);
      StopLocked();
      if (!writer_started && state.stage != Stage::closed) {
        state.cleanup_failed = loan && loan->Close() != S_OK;
        if (!state.cleanup_failed) state.stage = Stage::closed;
      }
    }
    Pulse();
  }

  void ClearInput() {
    {
      std::lock_guard<std::mutex> held(mutex);
      input.reset();
      input_busy = false;
      state.cleanup_failed = false;
      if (state.stage == Stage::stopping) queue.Seal();
      else state.stage = Stage::paused;
      wake.notify_all();
    }
    Pulse();
  }

  void RunInput(const std::function<bool()>& can_open) {
    {
      MonitorMediaContext media;
      std::shared_ptr<VoiceMemoInput> original;
      try {
        if (media.ready()) original = std::make_shared<VoiceMemoInput>(queue, factory);
        bool permit = false;
        {
          std::lock_guard<std::mutex> held(mutex);
          permit = original && state.stage == Stage::attaching;
          if (permit) input = original;
        }
        const auto opened = permit && can_open() ? original->Open() : E_ABORT;
        const bool still_allowed = opened == S_OK && can_open();
        bool live = false;
        {
          std::lock_guard<std::mutex> held(mutex);
          live = still_allowed && state.stage == Stage::attaching;
          if (live) {
            state.stage = Stage::recording;
            state.input_opened = true;
          }
        }
        if (live) {
          Pulse();
          // Same microphone-meter cadence as Android VoiceMemoNativeProgram.
          auto level_at = GetTickCount64() + 100;
          while (original->Read() == S_OK) {
            const auto now = GetTickCount64();
            if (now >= level_at) {
              level_at = now + 100;
              Pulse();
            }
          }
        }
      } catch (...) {
        // The acquired reader still drains on this same worker below.
      }
      {
        std::lock_guard<std::mutex> held(mutex);
        if (state.stage == Stage::recording) {
          state.interrupted = true;
          state.stage = Stage::pausing;
        }
      }
      Pulse();  // A withdrawn input can be visible while Flush is still pending.
      if (original) {
        original->Retire();
        for (;;) {
          const auto generation = RetryGeneration();
          if (original->Close() == S_OK) break;
          WaitForRetry(generation);
        }
      }
    }
    ClearInput();
  }

  std::uint64_t RetryGeneration() {
    const std::lock_guard<std::mutex> held(mutex);
    return retry;
  }

  void WaitForRetry(std::uint64_t generation) {
    {
      const std::lock_guard<std::mutex> held(mutex);
      state.cleanup_failed = true;
    }
    Pulse();
    std::unique_lock<std::mutex> held(mutex);
    wake.wait(held, [this, generation] { return retry != generation; });
  }

  void RunWriter() {
    MonitorMediaContext media;
    std::unique_ptr<MonitorRecordingFile> file;
    std::unique_ptr<MonitorPcmPump> writer;
    auto encoded = E_ABORT;
    bool run = false;
    try {
      if (media.ready() && Snapshot().stage == Stage::preparing) {
        writer = std::make_unique<MonitorPcmPump>(queue);
        file = std::make_unique<MonitorRecordingFile>(support, [this] {
          Stop();  // A bounded fragment limit retires this take's input.
        });
        const auto opened = file->Create(path, file_id, loan->budget, loan.get());
        encoded = opened;
        if (opened == S_OK) {
          std::lock_guard<std::mutex> held(mutex);
          run = state.stage == Stage::preparing;
          if (run) state.stage = Stage::ready;
        }
      }
      if (run) {
        Pulse();
        encoded = writer->Run(file->stream());
      }
    } catch (...) {
      encoded = E_FAIL;
    }
    {
      std::unique_lock<std::mutex> held(mutex);
      StopLocked();
      wake.wait(held, [this] { return !input_busy; });
    }
    for (;;) {
      const auto generation = RetryGeneration();
      const auto result =
          run ? writer->Close() : MonitorAacClose{true, false, encoded, S_OK};
      auto release = result.resources_closed ? (file ? file->Close() : S_OK)
                                             : result.cleanup_status;
      if (result.resources_closed && release == S_OK) release = loan->Close();
      if (!result.resources_closed || release != S_OK) {
        WaitForRetry(generation);
        continue;
      }
      const auto physical = file ? file->failure() : S_OK;
      const bool limit = file && file->quota_prefix() &&
                         physical == kMonitorRecordingLimit &&
                         (encoded == S_OK || encoded == kMonitorRecordingLimit) &&
                         (result.encoding_status == S_OK ||
                          result.encoding_status == kMonitorRecordingLimit);
      {
        std::lock_guard<std::mutex> held(mutex);
        state.bytes = file ? file->closed_audio_bytes() : 0;
        state.limited = limit;
        state.valid = state.bytes > 0 &&
                      ((encoded == S_OK && physical == S_OK &&
                        result.content_finalized) || limit);
        state.failed = !state.valid && encoded != E_ABORT;
        state.cleanup_failed = false;
        state.stage = Stage::closed;
      }
      Pulse();
      return;
    }
  }

  State Snapshot() const {
    const std::lock_guard<std::mutex> held(mutex);
    auto snapshot = state;
    if (snapshot.stage == Stage::recording && input)
      snapshot.peak = input->peak();
    return snapshot;
  }

  const std::wstring support, path;
  const std::string file_id;
  const std::unique_ptr<MonitorRecordingMemoLoan> loan;
  const std::function<void()> changed;
  const VoiceMemoInput::ReaderFactory factory;
  LocalPcmQueue queue;
  mutable std::mutex mutex;
  std::condition_variable wake;
  State state;
  std::shared_ptr<VoiceMemoInput> input;
  bool writer_started = false, input_busy = false;
  std::uint64_t retry = 0;
};

VoiceMemoTake::VoiceMemoTake(std::wstring support, std::wstring path,
                             std::string file,
                             std::unique_ptr<MonitorRecordingMemoLoan> loan,
                             std::function<void()> changed,
                             VoiceMemoInput::ReaderFactory factory)
    : work_(std::make_shared<Work>(std::move(support), std::move(path), std::move(file),
                                   std::move(loan), std::move(changed), std::move(factory))) {}
VoiceMemoTake::~VoiceMemoTake() { work_->Stop(); }
bool VoiceMemoTake::StartWriter() { return work_->StartWriter(); }
bool VoiceMemoTake::AttachInput(std::function<bool()> can_open) {
  return work_->AttachInput(std::move(can_open));
}
bool VoiceMemoTake::Pause() { return work_->Pause(); }
void VoiceMemoTake::Stop() { work_->Stop(); }
VoiceMemoTake::State VoiceMemoTake::Snapshot() const { return work_->Snapshot(); }

}  // namespace nonet
