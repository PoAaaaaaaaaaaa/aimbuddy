// Visual adaptation of the user-supplied 起源UI by @Hackercracking.
// Original notice: 随缘开源 @Hackercracking；仅供学习与交流，请保留署名。
// No reference executables, touch-injection code or prebuilt ImGui libraries are used.
#ifndef AIMBUDDY_RENDERER_ORIGIN_MENU_H
#define AIMBUDDY_RENDERER_ORIGIN_MENU_H

#include <string>
#include "imgui/imgui.h"
#include "settings/settings.h"

namespace aimbuddy::origin {

enum class Page { Home, Visuals, Detection, Aim, Touch, Performance, System, Count };
enum class Action { None, Save, EditTouchArea, ResetTouchArea, LearnColour, OpenHome, OpenModels, OpenTouch, OpenSettings, Stop };

// Read-only facts from the application. No demo counters and no cached copy of editable settings.
struct Runtime {
    bool running = false;
    bool colourDetection = false;
    bool helperConnected = false;
    bool fingerDown = false;
    int lockedTrack = -1;
    int targets = 0;
    int inputSize = 0;
    int classes = 0;
    float renderFps = 0.0f;
    float detectionFps = 0.0f;
    float frameAgeMs = 0.0f;
    float inferenceMs = 0.0f;
    float captureWaitMs = 0.0f;
    float preprocessMs = 0.0f;
    float queueMs = 0.0f;
    float resultWaitMs = 0.0f;
    float decodeMs = 0.0f;
    float trackingMs = 0.0f;
    float observerMs = 0.0f;
    float captureGrabMs = 0.0f;
    unsigned long long replacedFrames = 0;
    std::string modelName;
    std::string backend;
    std::string backendNote;
    std::string captureRoute;
    std::string touchStatus;
    std::string version;
};

struct State {
    Page page = Page::Home;
    std::string notice;
    double noticeUntil = 0.0;
};
struct Result {
    bool changed = false;
    bool open = true;
    Action action = Action::None;
    ImVec4 bounds;  // screen-space left, top, right, bottom
    ImVec4 scrollArea;
};

// The same geometry is used before opening (secure shield) and while drawing.
ImVec2 WindowSize(const ImVec2& viewport, float density, float scale);
ImVec2 WindowPosition(const Settings&, const ImVec2& viewport, const ImVec2& size, const ImVec2& fallback);
Result Draw(State&, Settings&, const Runtime&, const ImVec2& viewport, float density, const ImVec2& fallback, float& pendingScroll);
const char* PageTitle(Page page, int language);
void Notice(State&, const char* text);

}  // namespace aimbuddy::origin
#endif
