#ifndef NONET_WINDOWS_VOICE_MEMO_WINDOW_H_
#define NONET_WINDOWS_VOICE_MEMO_WINDOW_H_

#include <windows.h>

#include <memory>

namespace flutter { class BinaryMessenger; }
namespace nonet {

class LocalMediaIndicator;

class VoiceMemoWindow final {
 public:
  static std::unique_ptr<VoiceMemoWindow> Create(
      HWND, flutter::BinaryMessenger*, LocalMediaIndicator&) noexcept;
  ~VoiceMemoWindow();
  VoiceMemoWindow(const VoiceMemoWindow&) = delete;
  VoiceMemoWindow& operator=(const VoiceMemoWindow&) = delete;

  bool Message(HWND, UINT) noexcept;
  void Detach() noexcept;

 private:
  struct Impl;
  explicit VoiceMemoWindow(std::shared_ptr<Impl>);
  std::shared_ptr<Impl> impl_;
};

}  // namespace nonet
#endif
