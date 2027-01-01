#ifndef RUNNER_FLUTTER_WINDOW_H_
#define RUNNER_FLUTTER_WINDOW_H_

#include <flutter/dart_project.h>
#include <flutter/flutter_view_controller.h>
#include <flutter/method_channel.h>
#include <flutter/encodable_value.h>

#include <memory>

#include "win32_window.h"
#include "../native/local_media_indicator.h"

namespace nonet { class VoiceMemoWindow; }

// A window that does nothing but host a Flutter view.
class FlutterWindow : public Win32Window {
 public:
  // Creates a new FlutterWindow hosting a Flutter view running |project|.
  explicit FlutterWindow(const flutter::DartProject& project);
  virtual ~FlutterWindow();

 protected:
  // Win32Window:
  bool OnCreate() override;
  void OnDestroy() override;
  LRESULT MessageHandler(HWND window, UINT const message, WPARAM const wparam,
                         LPARAM const lparam) noexcept override;

 private:
  // The project to run.
  flutter::DartProject project_;

  // Owned UI-thread suspend lease: never inhibits display timeout or locking.
  std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> relay_channel_;
  bool relay_active_ = false;

  bool SetTaskPreviewProtection(bool enabled);
  bool protected_task_preview_ = false;
  unsigned long long lock_window_identity_ = 0;
  std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>>
      lock_window_channel_;

  // Lifetime token of this lock-window channel instance, created at each
  // channel installation with its identity. Never initialized here:
  // Win32Window::Create calls Destroy() first, which would expire a
  // member-initialized token before the first installation. The registered
  // handler keeps only a weak copy: if this window is destroyed inside a
  // reentrant ShowWindow the token expires and the handler touches no
  // borrowed member again.
  std::shared_ptr<void> lock_window_life_;


  // Survives the engine so its indicator cannot disappear before native media
  // has drained. OnDestroy retires callbacks before destroying the messenger.
  std::unique_ptr<nonet::LocalMediaIndicator> local_media_indicator_;
  std::unique_ptr<nonet::VoiceMemoWindow> voice_memo_window_;

  // The Flutter instance hosted by this window.
  std::unique_ptr<flutter::FlutterViewController> flutter_controller_;
};

#endif  // RUNNER_FLUTTER_WINDOW_H_
