#include "voice_memo_window.h"

#include <flutter/encodable_value.h>
#include <flutter/method_channel.h>
#include <flutter/standard_method_codec.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

#include "../../native/local_media_ownership.h"
#include "local_media_indicator.h"
#include "voice_memo_take.h"

namespace nonet {
namespace {
using Value = flutter::EncodableValue;
using Map = flutter::EncodableMap;
using Reply = flutter::MethodResult<Value>;
using Call = flutter::MethodCall<Value>;
using Stage = VoiceMemoTake::Stage;

const Value* Field(const Map& args, const char* key) {
  const auto found = args.find(Value(key));
  return found == args.end() ? nullptr : &found->second;
}
const std::string& Text(const Map& args, const char* key) {
  const auto* value = Field(args, key);
  const auto* text = value ? std::get_if<std::string>(value) : nullptr;
  if (!text) throw std::invalid_argument("Local memo field unavailable");
  return *text;
}
std::int64_t Number(const Map& args, const char* key) {
  if (const auto* value = Field(args, key)) {
    if (const auto* number = std::get_if<std::int64_t>(value)) return *number;
    if (const auto* number = std::get_if<std::int32_t>(value)) return *number;
  }
  throw std::invalid_argument("Local memo number unavailable");
}
bool Hash(const std::string& value) {
  return value.size() == 64 &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}
std::wstring WindowsPath(const std::string& path) {
  if (path.empty() || path.size() > 32767 || path.find('\0') != std::string::npos)
    return {};
  const auto size = static_cast<int>(path.size());
  const auto units = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                         path.data(), size, nullptr, 0);
  if (units <= 0) return {};
  std::wstring result(static_cast<std::size_t>(units), L'\0');
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), size,
                          result.data(), units) != units) return {};
  return result;
}
bool Same(const LocalVoiceMemoIndicator& a, const LocalVoiceMemoIndicator& b) {
  return a.token == b.token && a.account == b.account && a.file == b.file;
}
Map Binding(const LocalVoiceMemoIndicator& original) {
  return {{Value("token"), Value(original.token)},
          {Value("account"), Value(original.account)},
          {Value("fileId"), Value(original.file)}};
}
Map Receipt(const LocalVoiceMemoIndicator& original, bool released,
            const VoiceMemoTake::State& state) {
  auto receipt = Binding(original);
  receipt[Value("released")] = Value(released);
  receipt[Value("valid")] = Value(released && state.valid);
  receipt[Value("bytes")] = Value(std::int64_t(released ? state.bytes : 0));
  return receipt;
}
void Complete(std::unique_ptr<Reply>& slot, Value value) {
  if (auto reply = std::move(slot)) reply->Success(value);
}

// Workers send only a coalesced wake. The original window reads its own
// current take when dispatching the message.
struct WakeWindow {
  WakeWindow(HWND window, UINT message) : window(window), message(message) {}
  void Post() noexcept {
    const auto target = window.load();
    if (target && !queued.exchange(true) && !PostMessageW(target, message, 0, 0))
      queued.store(false);
  }
  std::atomic<HWND> window;
  const UINT message;
  std::atomic<bool> queued{false};
};

struct Purpose {
  LocalVoiceMemoIndicator indicator;
  std::unique_ptr<VoiceMemoTake> take;
  std::unique_ptr<Reply> attach, pause, stop;
  bool visual_paused = false, finish_requested = false, from_shell = false;
  bool interruption_sent = false;
  std::optional<VoiceMemoTake::State> closed;
};
}  // namespace

struct VoiceMemoWindow::Impl : std::enable_shared_from_this<Impl> {
  Impl(HWND window, UINT message, LocalMediaIndicator& indication)
      : wake(std::make_shared<WakeWindow>(window, message)), indication(indication) {}

  void Attach(flutter::BinaryMessenger* messenger) {
    channel = std::make_shared<flutter::MethodChannel<Value>>(
        messenger, "fr.pmietlicki.nonetchat/voice_memos",
        &flutter::StandardMethodCodec::GetInstance());
    const auto weak = weak_from_this();
    channel->SetMethodCallHandler([weak](const Call& call, auto reply) {
      if (const auto self = weak.lock()) self->Dispatch(call, std::move(reply));
    });
  }

  void Send(const std::shared_ptr<Purpose>& original, const char* method,
            const char* key, Value value) {
    const auto messenger = channel;
    if (!messenger || (original != purpose && (purpose || original != last))) return;
    auto fields = Binding(original->indicator);
    fields[Value(key)] = std::move(value);
    messenger->InvokeMethod(method, std::make_unique<Value>(std::move(fields)));
  }

  void Finish(const std::shared_ptr<Purpose>& original, bool shell = false) {
    const bool notify_flutter = shell && !original->from_shell &&
                                !original->finish_requested;
    original->finish_requested = true;
    original->from_shell |= shell;
    if (original->take) original->take->Stop();
    wake->Post();
    // Let Flutter begin finishing while the original native owners drain.
    // The matching Stop receipt still waits for their actual closure.
    if (notify_flutter) Send(original, "state", "event", Value("stopped"));
  }

  bool AttachInput(const std::shared_ptr<Purpose>& original) {
    if (original != purpose || original->finish_requested ||
        !indication.MemoForeground(original->indicator) ||
        original != purpose || original->finish_requested) return false;
    const auto scope = wake;
    const HWND window = scope->window.load();
    return original->take->AttachInput([scope, window] {
      return window && scope->window.load() == window && WindowsMediaForeground(window);
    });
  }

  void Dispatch(const Call& call, std::unique_ptr<Reply> reply) noexcept {
    if (!channel || GetCurrentThreadId() != thread) return;
    try {
      const auto& method = call.method_name();
      if (method == "capabilities") {
        reply->Success(Value(1));
        return;
      }
      const auto* args = call.arguments() ? std::get_if<Map>(call.arguments()) : nullptr;
      if (!args) throw std::invalid_argument("Missing memo binding");
      LocalVoiceMemoIndicator requested;
      requested.token = Text(*args, "token");
      requested.account = Text(*args, "account");
      requested.file = Text(*args, "fileId");
      if (!Hash(requested.account) ||
          !LocalMediaOwnership<std::uint16_t>::ValidToken(requested.token) ||
          !LocalMediaOwnership<std::uint16_t>::ValidToken(requested.file))
        throw std::invalid_argument("Invalid memo binding");

      if (method == "present") {
        if (purpose) return Complete(reply, Value(false));
        requested.title = Text(*args, "title");
        requested.preparing = Text(*args, "preparing");
        requested.recording = Text(*args, "recording");
        requested.paused = Text(*args, "paused");
        requested.finish = Text(*args, "finish");
        requested.finishing = Text(*args, "finishing");
        const auto* rtl = Field(*args, "rightToLeft");
        requested.right_to_left = rtl && std::get_if<bool>(rtl) && std::get<bool>(*rtl);
        auto original = std::make_shared<Purpose>();
        original->indicator = std::move(requested);
        purpose = original;
        const auto weak = weak_from_this();
        const std::weak_ptr<Purpose> bound = original;
        const bool shown = indication.PresentMemo(original->indicator, [weak, bound] {
          const auto self = weak.lock();
          const auto selected = bound.lock();
          if (self && selected && self->purpose == selected)
            self->Finish(selected, true);
        });
        if (!shown) Finish(original);
        Complete(reply, Value(shown && !original->finish_requested));
        return;
      }

      const auto original = purpose;
      if (!original || !Same(original->indicator, requested)) {
        if (method == "stop") {
          if (last && Same(last->indicator, requested))
            return Complete(reply, Value(Receipt(requested, true, *last->closed)));
          return Complete(reply, Value(Receipt(requested, true, {})));
        }
        return Complete(reply, Value(false));
      }
      if (method == "stop") {
        if (original->stop) return Complete(reply, Value(Receipt(requested, false, {})));
        original->stop = std::move(reply);
        Finish(original);
        return;
      }
      if (original->finish_requested) return Complete(reply, Value(false));
      if (method == "start") {
        if (original->take || original->attach || !indication.MemoForeground(requested) ||
            original != purpose || original->finish_requested)
          return Complete(reply, Value(false));
        const auto path = WindowsPath(Text(*args, "path"));
        const auto file_budget = Number(*args, "fileBudget");
        const auto file_lock = Number(*args, "fileLock");
        if (path.empty() || Text(*args, "fileAccount") != requested.account ||
            file_budget <= 0 || file_lock <= 0 ||
            static_cast<std::uint64_t>(file_lock) > std::numeric_limits<std::uintptr_t>::max())
          return Complete(reply, Value(false));
        auto loan = std::make_unique<MonitorRecordingMemoLoan>(
            requested.account, Text(*args, "fileBinding"),
            static_cast<std::uint64_t>(file_budget));
        if (loan->Duplicate(reinterpret_cast<HANDLE>(
                static_cast<std::uintptr_t>(file_lock))) != S_OK)
          return Complete(reply, Value(false));
        const auto scope = wake;
        original->take = std::make_unique<VoiceMemoTake>(
            MonitorRecordingSupportDirectory(), path, requested.file,
            std::move(loan), [scope] { scope->Post(); });
        original->attach = std::move(reply);
        if (!original->take->StartWriter()) Finish(original);
        return;
      }
      if (!original->take || original->attach) return Complete(reply, Value(false));
      if (method == "pause") {
        if (original->pause || !original->take->Pause())
          return Complete(reply, Value(false));
        original->pause = std::move(reply);
        wake->Post();
      } else if (method == "resume") {
        if (original->pause || !AttachInput(original)) {
          if (original->take->Snapshot().stage == Stage::pausing)
            original->take->Pause();  // Retire that input; require a fresh Resume.
          return Complete(reply, Value(false));
        }
        original->attach = std::move(reply);
      } else {
        reply->NotImplemented();
      }
    } catch (...) {
      try { Complete(reply, Value(false)); } catch (...) {}
    }
  }

  void Drain() {
    const auto original = purpose;
    if (!channel || !original) return;
    auto state = original->take ? original->take->Snapshot() : VoiceMemoTake::State{};
    if (!original->take && original->finish_requested) state.stage = Stage::closed;
    if (state.stage == Stage::closed) {
      if (!indication.ReleaseMemo(original->indicator)) {
        Complete(original->stop, Value(Receipt(original->indicator, false, {})));
        Complete(original->attach, Value(false));
        Complete(original->pause, Value(false));
        return;
      }
      original->closed = state;
      last = original;
      if (purpose == original) purpose.reset();
      Complete(original->attach, Value(false));
      Complete(original->pause, Value(false));
      if (original->stop)
        Complete(original->stop, Value(Receipt(original->indicator, true, state)));
      else if (original->take && !original->from_shell)
        Send(original, "state", "event", Value(state.limited ? "limit" :
                                              state.failed ? "failed" : "stopped"));
      return;
    }
    if (state.cleanup_failed) {
      Complete(original->attach, Value(false));
      Complete(original->pause, Value(false));
      Complete(original->stop, Value(Receipt(original->indicator, false, {})));
    }
    if (original->finish_requested) return;
    if (state.stage == Stage::ready) {
      if (!AttachInput(original)) Finish(original);
      return;
    }
    if (state.stage == Stage::recording && original->attach) {
      const bool ready = indication.MemoForeground(original->indicator) &&
          indication.UpdateMemo(original->indicator, LocalMediaIndicator::MemoState::recording);
      original->visual_paused = false;
      original->interruption_sent = false;
      Complete(original->attach, Value(ready && !original->finish_requested));
      if (!ready) Finish(original);
    }
    if (state.interrupted && !original->interruption_sent &&
        state.stage != Stage::recording && !original->finish_requested) {
      original->interruption_sent = true;
      Send(original, "state", "event", Value("interrupted"));
    }
    if (state.stage == Stage::paused && !original->visual_paused) {
      if (!state.input_opened) {
        Complete(original->attach, Value(false));
        return;
      }
      if (!indication.UpdateMemo(original->indicator, LocalMediaIndicator::MemoState::paused)) {
        Finish(original);
        return;
      }
      original->visual_paused = true;
      Complete(original->attach, Value(state.input_opened));
      Complete(original->pause, Value(true));
    } else if (state.stage == Stage::paused) {
      Complete(original->attach, Value(false));  // Resume could not attach.
      Complete(original->pause, Value(true));
    }
    if (state.stage == Stage::recording && !original->finish_requested)
      Send(original, "level", "peak", Value(state.peak));
  }

  void Detach() noexcept {
    wake->window.store(nullptr);
    try {
      if (channel) channel->SetMethodCallHandler(nullptr);
      channel.reset();
      if (purpose) {
        if (purpose->take) purpose->take->Stop();
        purpose.reset();
      }
      last.reset();
    } catch (...) {
    }
  }

  const DWORD thread = GetCurrentThreadId();
  const std::shared_ptr<WakeWindow> wake;
  LocalMediaIndicator& indication;
  std::shared_ptr<flutter::MethodChannel<Value>> channel;
  std::shared_ptr<Purpose> purpose, last;
};

VoiceMemoWindow::VoiceMemoWindow(std::shared_ptr<Impl> impl)
    : impl_(std::move(impl)) {}
VoiceMemoWindow::~VoiceMemoWindow() { Detach(); }

std::unique_ptr<VoiceMemoWindow> VoiceMemoWindow::Create(
    HWND window, flutter::BinaryMessenger* messenger,
    LocalMediaIndicator& indication) noexcept {
  if (!window || !messenger) return nullptr;
  const auto message = RegisterWindowMessageW(L"NoNetChat.VoiceMemo.1");
  if (!message) return nullptr;
  try {
    auto impl = std::make_shared<Impl>(window, message, indication);
    impl->Attach(messenger);
    return std::unique_ptr<VoiceMemoWindow>(new VoiceMemoWindow(std::move(impl)));
  } catch (...) {
    return nullptr;
  }
}

bool VoiceMemoWindow::Message(HWND window, UINT message) noexcept {
  const auto impl = impl_;
  if (message != impl->wake->message || window != impl->wake->window.load() ||
      GetCurrentThreadId() != impl->thread) return false;
  impl->wake->queued.store(false);
  try { impl->Drain(); }
  catch (...) {
    try { if (impl->purpose) impl->Finish(impl->purpose); } catch (...) {}
  }
  return true;
}

void VoiceMemoWindow::Detach() noexcept { impl_->Detach(); }
}  // namespace nonet
