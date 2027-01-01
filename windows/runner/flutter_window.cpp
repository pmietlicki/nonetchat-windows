#include "flutter_window.h"

#include "../native/voice_memo_window.h"
#include "../native/local_media_indicator.h"

#include <flutter/standard_method_codec.h>
#include <flutter_plugin_registrar.h>

#include <dwmapi.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <optional>
#include <string>

#include "flutter/generated_plugin_registrant.h"
#include "resource.h"

namespace {

std::atomic<unsigned long long> next_lock_window_identity{0};

void SupplyPrivateTaskPreview(HWND hwnd, UINT message, LPARAM dimensions) {
  constexpr int side = 64;
  const bool thumbnail = message == WM_DWMSENDICONICTHUMBNAIL;
  const int width = thumbnail ? std::min<int>(HIWORD(dimensions), side) : side;
  const int height = thumbnail ? std::min<int>(LOWORD(dimensions), side) : side;
  if (width <= 0 || height <= 0) return;

  BITMAPINFO image{};
  image.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  image.bmiHeader.biWidth = width;
  image.bmiHeader.biHeight = -height;
  image.bmiHeader.biPlanes = 1;
  image.bmiHeader.biBitCount = 32;
  image.bmiHeader.biCompression = BI_RGB;
  void* pixels = nullptr;
  const auto bitmap =
      CreateDIBSection(nullptr, &image, DIB_RGB_COLORS, &pixels, nullptr, 0);
  if (!bitmap) return;
  if (pixels) {
    std::fill_n(static_cast<std::uint32_t*>(pixels), width * height, 0xff202020u);
    if (thumbnail)
      DwmSetIconicThumbnail(hwnd, bitmap, 0);
    else
      DwmSetIconicLivePreviewBitmap(hwnd, bitmap, nullptr, 0);
  }
  DeleteObject(bitmap);
}

}  // namespace

FlutterWindow::FlutterWindow(const flutter::DartProject& project)
    : project_(project) {}

FlutterWindow::~FlutterWindow() {
  // The base destructor cannot dispatch to our override. Also cover a partial
  // OnCreate failure while the engine and its messenger are still alive.
  OnDestroy();
}

bool FlutterWindow::OnCreate() {
  if (!Win32Window::OnCreate()) {
    return false;
  }

  RECT frame = GetClientArea();

  // The size here must match the window dimensions to avoid unnecessary surface
  // creation / destruction in the startup path.
  flutter_controller_ = std::make_unique<flutter::FlutterViewController>(
      frame.right - frame.left, frame.bottom - frame.top, project_);
  // Ensure that basic setup of the controller was successful.
  if (!flutter_controller_->engine() || !flutter_controller_->view()) {
    return false;
  }
  RegisterPlugins(flutter_controller_->engine());
  SetChildContent(flutter_controller_->view()->GetNativeWindow());
  // Optional media admission must not prevent ordinary offline messaging if
  // the native indicator cannot initialize. Start then fails closed through
  // the missing channel; it never acquires a microphone without indication.
  const auto media_registrar =
      flutter_controller_->engine()->GetRegistrarForPlugin(
          "NoNetChatLocalMedia");
  local_media_indicator_ = nonet::LocalMediaIndicator::Create(
      flutter_controller_->engine()->messenger(),
      nonet::MakeWindowsLocalMediaPlatform(GetHandle(), IDI_APP_ICON),
      media_registrar
          ? FlutterDesktopPluginRegistrarGetMessenger(media_registrar)
          : nullptr);
#if defined(NONETCHAT_WINDOWS_VOICE_MEMO)
  if (local_media_indicator_) {
    voice_memo_window_ = nonet::VoiceMemoWindow::Create(
        GetHandle(), flutter_controller_->engine()->messenger(),
        *local_media_indicator_);
  }
#endif
  relay_channel_ =
      std::make_unique<flutter::MethodChannel<flutter::EncodableValue>>(
          flutter_controller_->engine()->messenger(), "com.nonetchat/relay",
          &flutter::StandardMethodCodec::GetInstance());
  relay_channel_->SetMethodCallHandler([this](const auto& call, auto result) {
    SYSTEM_POWER_STATUS power{};
    const bool known =
        GetSystemPowerStatus(&power) && power.ACLineStatus != 255;
    const bool powered = known && power.ACLineStatus == 1;
    if (call.method_name() == "state") {
      flutter::EncodableMap state;
      state[flutter::EncodableValue("powered")] =
          known ? flutter::EncodableValue(powered) : flutter::EncodableValue();
      result->Success(flutter::EncodableValue(state));
    } else if (call.method_name() == "active") {
      const auto* args = std::get_if<flutter::EncodableMap>(call.arguments());
      bool wanted = false;
      if (args) {
        auto value = args->find(flutter::EncodableValue("enabled"));
        if (value != args->end()) {
          if (const auto* enabled = std::get_if<bool>(&value->second))
            wanted = *enabled;
        }
      }
      const bool active = wanted && powered;
      const auto ok = SetThreadExecutionState(
          ES_CONTINUOUS | (active ? ES_SYSTEM_REQUIRED : 0));
      if (ok) relay_active_ = active;
      if (!ok)
        result->Error("UNAVAILABLE", "Suspend lease unavailable");
      else
        result->Success(flutter::EncodableValue(relay_active_));
    } else
      result->NotImplemented();
  });

  lock_window_identity_ = ++next_lock_window_identity;
  lock_window_channel_ =
      std::make_unique<flutter::MethodChannel<flutter::EncodableValue>>(
          flutter_controller_->engine()->messenger(),
          "com.nonetchat/application_lock_window",
          &flutter::StandardMethodCodec::GetInstance());
  // Create the lifetime token at each channel installation, with this
  // installation's identity: Win32Window::Create calls Destroy() first, so
  // a token initialized as a member would already be expired here.
  lock_window_life_ =
      std::make_shared<unsigned long long>(lock_window_identity_);
  const HWND request_window_hwnd = GetHandle();
  const unsigned long long request_window_identity = lock_window_identity_;
  const std::weak_ptr<void> request_window_life = lock_window_life_;
  lock_window_channel_->SetMethodCallHandler(
      [this, request_window_hwnd, request_window_identity,
       request_window_life](const auto& call, auto result) {
        if (call.method_name() == "identity") {
          result->Success(flutter::EncodableValue(
              std::to_string(lock_window_identity_)));
          return;
        }
        if (call.method_name() == "restoreRequestWindow") {
          // Refuse a dead instance before consulting any member: OnDestroy
          // expires the token first, and the isolate that sent this call
          // belongs to the same destroyed engine, so answer nothing.
          if (request_window_life.expired()) {
            return;
          }
          const auto* args =
              std::get_if<flutter::EncodableMap>(call.arguments());
          bool restored = false;
          if (args && args->size() == 1u) {
            const auto window = args->find(flutter::EncodableValue("window"));
            if (window != args->end() &&
                window->second == flutter::EncodableValue(
                    std::to_string(request_window_identity))) {
              // ShowWindow may reenter, destroy this window and destroy this
              // closure: copy by value what is used after the native call
              // and never re-read a capture or a member afterwards.
              const std::weak_ptr<void> life = request_window_life;
              restored = nonet::RestoreRequestWindow(
                  request_window_hwnd, [life] { return !life.expired(); });
              if (life.expired()) {
                // Instance destroyed inside ShowWindow: channel and engine
                // are gone, answer nothing and touch nothing borrowed.
                return;
              }
            }
          }
          result->Success(flutter::EncodableValue(restored));
          return;
        }
        if (call.method_name() != "setProtected") {
          result->NotImplemented();
          return;
        }
        const auto* args = std::get_if<flutter::EncodableMap>(call.arguments());
        if (!args) {
          result->Success(flutter::EncodableValue(false));
          return;
        }
        const auto window = args->find(flutter::EncodableValue("window"));
        const auto mode = args->find(flutter::EncodableValue("enabled"));
        const auto* enabled = mode == args->end()
            ? nullptr : std::get_if<bool>(&mode->second);
        result->Success(flutter::EncodableValue(
            enabled && window != args->end() &&
            window->second == flutter::EncodableValue(
                std::to_string(lock_window_identity_)) &&
            SetTaskPreviewProtection(*enabled)));
      });

  flutter_controller_->engine()->SetNextFrameCallback([&]() { this->Show(); });

  // Flutter can complete the first frame before the "show window" callback is
  // registered. The following call ensures a frame is pending to ensure the
  // window is shown. It is a no-op if the first frame hasn't completed yet.
  flutter_controller_->ForceRedraw();

  return true;
}

bool FlutterWindow::SetTaskPreviewProtection(bool enabled) {
  const auto hwnd = GetHandle();
  if (!hwnd) return false;
  if (enabled == protected_task_preview_) return true;
  const BOOL wanted = enabled ? TRUE : FALSE;
  const BOOL original = protected_task_preview_ ? TRUE : FALSE;
  if (FAILED(DwmSetWindowAttribute(hwnd, DWMWA_HAS_ICONIC_BITMAP, &wanted,
                                  sizeof(wanted)))) {
    return false;
  }
  if (FAILED(DwmSetWindowAttribute(hwnd, DWMWA_FORCE_ICONIC_REPRESENTATION,
                                  &wanted, sizeof(wanted)))) {
    DwmSetWindowAttribute(hwnd, DWMWA_HAS_ICONIC_BITMAP, &original,
                          sizeof(original));
    return false;
  }
  protected_task_preview_ = enabled;
  DwmInvalidateIconicBitmaps(hwnd);
  return true;
}

void FlutterWindow::OnDestroy() {
  // Expire the channel lifetime token first: a reentrant ShowWindow may
  // destroy this window while the restore handler is still on the stack.
  lock_window_life_.reset();
  voice_memo_window_.reset();
  if (lock_window_channel_) lock_window_channel_->SetMethodCallHandler(nullptr);
  lock_window_channel_.reset();
  if (local_media_indicator_) local_media_indicator_->DetachBeforeEngineClose();
  // The FFI backend has no Flutter plugin destructor. Close callback admission
  // before destroying the Dart isolate, without loading an unused DLL.
  if (const auto module =
          GetModuleHandleW(L"flutter_local_notifications_windows.dll")) {
    using CloseNotifications = void (*)();
    const auto close = reinterpret_cast<CloseNotifications>(
        GetProcAddress(module, "nonet_close_notification_callbacks"));
    if (close) close();
  }
  if (relay_active_) SetThreadExecutionState(ES_CONTINUOUS);
  relay_active_ = false;
  if (relay_channel_) relay_channel_->SetMethodCallHandler(nullptr);
  relay_channel_.reset();
  if (flutter_controller_) {
    flutter_controller_ = nullptr;
  }
  if (local_media_indicator_) {
    local_media_indicator_->ReleaseAfterEngineClose();
    local_media_indicator_.reset();
  }

  Win32Window::OnDestroy();
}

LRESULT
FlutterWindow::MessageHandler(HWND hwnd, UINT const message,
                              WPARAM const wparam,
                              LPARAM const lparam) noexcept {
  if (voice_memo_window_ && voice_memo_window_->Message(hwnd, message)) return 0;
  if (protected_task_preview_ && (message == WM_DWMSENDICONICTHUMBNAIL ||
                                  message == WM_DWMSENDICONICLIVEPREVIEWBITMAP)) {
    SupplyPrivateTaskPreview(hwnd, message, lparam);
    return 0;
  }
  if (local_media_indicator_) {
    const auto result = local_media_indicator_->HandleWindowMessage(
        hwnd, message, wparam, lparam);
    if (result) return *result;
  }
  if (message == WM_POWERBROADCAST && relay_channel_) {
    SYSTEM_POWER_STATUS power{};
    if (relay_active_ &&
        (!GetSystemPowerStatus(&power) || power.ACLineStatus != 1)) {
      SetThreadExecutionState(ES_CONTINUOUS);
      relay_active_ = false;
    }
    relay_channel_->InvokeMethod("changed", nullptr);
  }
  // Give Flutter, including plugins, an opportunity to handle window messages.
  if (flutter_controller_) {
    std::optional<LRESULT> result =
        flutter_controller_->HandleTopLevelWindowProc(hwnd, message, wparam,
                                                      lparam);
    if (result) {
      return *result;
    }
  }

  switch (message) {
    case WM_FONTCHANGE:
      if (flutter_controller_)
        flutter_controller_->engine()->ReloadSystemFonts();
      break;
  }

  return Win32Window::MessageHandler(hwnd, message, wparam, lparam);
}
