#include "camera.h"
#include "alert.h"
#include "guest_process.h"
#include "host_names.h"
#include "photo_library.h"
#include <utility>

namespace ipa {
Camera::Camera(Process& app, SystemAlerts& alerts, bool pattern)
    : Camera(pattern, [&app, &alerts, pattern](Answer answer) {
        const bool zh = chinese();
        Alert::Page page;
        page.title = zh ? L"相机权限" : L"Camera permission";
        page.heading = pattern ? (zh ? L"允许此应用查看测试彩条吗？" : L"Allow this app to see test bars?")
                                : (zh ? L"允许此应用使用这台电脑的摄像头吗？" : L"Allow this app to use this PC’s camera?");
        page.message = zh ? L"仅在本次运行期间有效。使用时，窗口标题栏会显示“相机开启”。"
                          : L"Permission lasts until the app closes. The title bar shows “Camera on” during capture.";
        const auto name = permission_text(wide(app.display_name.empty() ? app.bundle_identifier : app.display_name), 60);
        page.message += (zh ? L"\n\n应用名称　" : L"\n\nApp name  ") + name;
        if (auto reason = permission_text(usage_description(app, "NSCameraUsageDescription"), 180); !reason.empty())
            page.message += (zh ? L"\n应用说明的用途　" : L"\nReason supplied by the app  ") + reason;
        page.buttons = zh ? std::vector<std::wstring>{L"允许", L"不允许"} : std::vector<std::wstring>{L"Allow", L"Don’t allow"};
        page.escape = page.preferred = 1;
        alerts.show(std::move(page), [answer = std::move(answer), interactive = alerts.asks_user()](int button)
                    -> std::optional<Alert::Page> {
            answer(button, interactive);
            return {};
        });
    }) {}
} // namespace ipa
