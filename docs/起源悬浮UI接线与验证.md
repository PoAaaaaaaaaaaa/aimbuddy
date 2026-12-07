# 起源风格悬浮 UI：接线与验证

日期：2026-12-07  
项目：`/storage/emulated/0/已验证可用开发版/aimbuddy`

## 改动范围

根据用户提供的 `起源UI.zip`，将原三标签悬浮菜单改为浅紫玻璃风格、左侧导航、圆角卡片、开关和浅色/深色主题。不是直接运行附件中的 ELF，也不替换附件里的 ImGui 静态库或触控驱动。

**所有可用功能接入现有软件实现。** 没有为附件里的雷达、载具、物资、游戏内存等演示项目伪造按钮。原有推理流水线优化和模型内容未改动。

## 页面与功能

| 页面 | 控件 / 显示 | 接入点 / 生效范围 |
|---|---|---|
| 主页 | 启用辅助、模型与导入、保存 | `Settings.assistEnabled`；模型页导航；原 `SettingsStore` 保存 |
| 主页 | 运行状态、模型、计算后端、检测率、目标数、帧龄、触控状态 | 读取 `DetectionPipeline`、`AimLoop`、服务真实模型名称和采集通道 |
| 主页 | 深色主题、固定窗口、比例、透明度、重置位置 | 新增 `overlayDark / Locked / Scale / Opacity / X / Y`，使用原设置文件持久化 |
| 绘制 | 方框、置信度、瞄准点、连线、计数、性能、颜色、线宽、范围 | 原绘制设置；新增 `showBoxes` 独立控制轮廓，不影响标签/瞄准点 |
| 检测 | 模型管理入口、模式选择、置信度、检测半径 | 模型管理保持原有导入/选择流程；检测模式下次启动生效 |
| 检测 | 取色、色相、容差、最低饱和度/亮度、最小高度 | 原 `startColourPicking()` 与 `ColourTarget` 参数；只有运行颜色检测且非防录屏时可取色 |
| 辅助 | 目标部位、强度、半径、优先级、到达行为、切换策略 | 原 `Settings` → `makeAimLoopConfig()` → `AimLoop` |
| 辅助 | 自动 PID、积分、微分、距离阈值、相机自动校准、增益、延迟、反转 Y | 原有控制器参数；自动 PID 开启时手动 PID 控件禁用；历史校准只读 |
| 触控 | 权限与测试入口、通道选择、触控手指状态 | 原触控权限页和 `AimLoop` 状态；通道下次启动生效 |
| 触控 | 屏幕编辑、重置、位置、半径、提示透明度 | 原 `openZoneEditor()` / `resetZone()` / 触控区域参数 |
| 性能 | 检测率、悬浮渲染 FPS、帧龄、预处理、推理、等待、解码、跟踪、回调、Root 抓帧 | 接入上轮新增分阶段统计；不以 UI FPS 冒充模型 FPS |
| 系统 | 返回主页、全部设置与更新、语言、采集通道 | `NotifyOverlayAction` → `NativeBridge` → `AssistService` → `MainActivity` |
| 系统 | 恢复默认、停止 | 恢复默认二次确认；停止走原服务关闭流程 |

### 页面跳转契约

`OverlayNavigation` 固定映射：0→home，1→models，2→touch，3→settings。未知数字/页面字符串拒绝；不允许传入任意 Intent 或网址。

`AssistService` 在主线程响应用户点击，携带 `EXTRA_PAGE` 打开已有 Activity；Activity 同时处理首次 Intent 和 `onNewIntent`。切换页面不强制停止检测。模型替换继续遵守原应用“运行中不可切换模型”的规则。

### 生效时机

- 主题、显示、辅助、阈值等实时设置由原设置读取路径生效。
- 模型/颜色检测模式、触控和采集通道标注“下次启动生效”，不伪装为已切换。
- Root 裁剪尺寸仍由原 helper 启动参数决定，页面已提示可能需要重启检测。
- 原检测模型、类别、精度、输入张量、NPU 选择策略未变。

## 触摸与防录屏

- 保留点窗口外关闭、长按悬浮球停止、菜单关闭时触摸穿透及卡死保护。
- 页面内部继续使用原 `DragScroller` 区分纵向滚动和横向滑条。
- 菜单外框、预先报告给 Kotlin 的 bounds 使用相同布局函数。
- 防录屏时禁用窗口拖动、比例变更、位置重置、恢复默认、取色/区域编辑和弹出颜色选择器，防止已覆盖的窗口移动出保护范围。
- 不透明度仅调整 UI 绘制，不突破 Android 12+ 原 `passThroughAlpha()` 限制。

## 验证

1. **真实 ImGui 无窗口测试**：使用项目本身的 ImGui 源码和当前 UI 代码生成绘制列表，验证 7 页 × 6 种视口，含 360×720、720×360、1080×2400、2400×1080、平板等尺寸；检查窗口不越界且存在绘制内容。
2. **点击测试**：辅助开关、方框开关、导航、模型/触控/设置入口、保存、编辑/重置区域、停止、恢复默认、取色及禁用状态均通过；最终 `0 failures`。
3. **新增设置单测**：4 项通过，覆盖存储回读、旧设置兼容、异常值/范围限制、并发设置合并与恢复默认。
4. **完整原生回归**：403 项，10 项失败；相较上轮 399 项/10 项失败，新增 4 项通过，失败名称集合完全一致。既有相机标定模拟及 screenrecord 环境测试未篡改。
5. **Android ARM64 编译检查**：`origin_menu.cpp`、`imgui_menu.cpp`、`menu_widgets.cpp`、`esp_jni.cpp` 等语法检查通过；Release/Debug 路径通过。`esp_jni` 检查沿用项目对历史 unused-variable 的屏蔽。
6. **字形覆盖**：字体 cmap 检查确认新 UI 及原 i18n 的中文字符均有字形。
7. **Kotlin 接线**：已有监听器安装/卸载、JNI 方法签名、Intent 页面白名单和 `onNewIntent` 做过源码核对；新增 `OverlayNavigationTest.kt`。本环境没有完整 Java/Gradle 构建，**Kotlin 单测未运行，不能等同于 APK 真机联调通过**。

## 预览

以下图片是当前 C++ UI 的 ImGui 绘制列表与字体图集离线渲染，并非已安装 APK 截图。模型名、数字和连接状态为测试夹具输入，不是当前设备实时读数。

- [浅色主页预览](悬浮UI-主页预览.png)
- [深色性能预览](悬浮UI-性能预览.png)

## 字体与来源

保留 `起源UI / @Hackercracking` 署名。新增 `OriginUI.ttf` 从附件 `OriginalUIFont.h` 的字节原样恢复，用于补齐原 Noto 小字库缺少的汉字；内部字体名为 OPPOSans H，厂商 Hanyi Fonts。

附件没有提供明确的字体再分发许可。当前为用户要求的本地集成，**发布 APK 前需要确认字体使用/分发许可，或更换成许可明确的完整/子集 CJK 字体**。原 Geist/Noto 字体及 OFL 文件保持不变。

## 文件与回滚

- 新 UI：`app/src/main/cpp/renderer/origin_menu.{h,cpp}`。
- 原绘制胶水：`renderer/imgui_menu.cpp`；控件：`renderer/menu_widgets.cpp`。
- Android 入口：`NativeBridge.kt / OverlayNative.kt / AssistService.kt / MainActivity.kt / OverlayNavigation.kt`。
- 原始备份、完整补丁、校验清单：项目根目录 `.ui-origin-20261207/`。
- UI 独立测试：`app/src/test/ui/run.sh`；原生设置测试与 Kotlin 导航测试已放入项目。

UI 回滚以 **完成上轮推理优化后的源码** 为基线，不会把推理优化撤销：

```sh
python3 .ui-origin-20261207/rollback.py --check
# 确认要撤销本轮 UI 后：
python3 .ui-origin-20261207/rollback.py --apply
```

## 当前限制与下一步

已完成源码集成、原生测试和预览，尚未构建/安装新 APK。已安装版本不会自动变化。下一步应构建 APK，实机验证服务页面跳转、手势、录屏保护、屏幕旋转和主线程负载，确认后再发布。
