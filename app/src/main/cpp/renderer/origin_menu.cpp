// 起源UI visual adaptation — 随缘开源 @Hackercracking，保留署名。
// All controls below edit the application's Settings, never a UI-only fake state.
#include "origin_menu.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include "imgui/imgui_internal.h"
#include "renderer/menu_widgets.h"

namespace aimbuddy::origin {
namespace {
namespace menu = aimbuddy::menu;
const char* L(int lang, const char* zh, const char* en, const char* ru = nullptr) {
    return lang == 1 ? zh : (lang == 2 && ru != nullptr ? ru : en);
}
ImVec4 rgb(unsigned c, float a = 1.0f) {
    return {float((c >> 16) & 255) / 255.0f, float((c >> 8) & 255) / 255.0f, float(c & 255) / 255.0f, a};
}
void palette(bool dark, float density) {
    ImGuiStyle& s = ImGui::GetStyle();
    if (dark) ImGui::StyleColorsDark(&s); else ImGui::StyleColorsLight(&s);
    s.Colors[ImGuiCol_Text] = rgb(dark ? 0xE8EAF4 : 0x293044);
    s.Colors[ImGuiCol_TextDisabled] = rgb(dark ? 0xA5ABC2 : 0x77809A);
    s.Colors[ImGuiCol_WindowBg] = rgb(dark ? 0x202233 : 0xF4F1FA, .97f);
    s.Colors[ImGuiCol_ChildBg] = rgb(0, 0);
    s.Colors[ImGuiCol_PopupBg] = rgb(dark ? 0x282B40 : 0xFAF9FE, .99f);
    s.Colors[ImGuiCol_Border] = rgb(dark ? 0x8C92B4 : 0xFFFFFF, dark ? .24f : .8f);
    s.Colors[ImGuiCol_Button] = rgb(dark ? 0x424467 : 0xE7E1F3, .8f);
    s.Colors[ImGuiCol_ButtonHovered] = rgb(dark ? 0x54557C : 0xDDD4EF);
    s.Colors[ImGuiCol_ButtonActive] = rgb(0x8974BF, .8f);
    s.Colors[ImGuiCol_FrameBg] = rgb(dark ? 0x393D58 : 0xFFFFFF, .65f);
    s.Colors[ImGuiCol_FrameBgHovered] = rgb(dark ? 0x525674 : 0xE3DDED);
    s.Colors[ImGuiCol_FrameBgActive] = rgb(dark ? 0x646A89 : 0xCFC4E6);
    s.Colors[ImGuiCol_Header] = rgb(0x9783C5, .35f);
    s.Colors[ImGuiCol_HeaderHovered] = rgb(0x9783C5, .5f);
    s.Colors[ImGuiCol_HeaderActive] = rgb(0x9783C5, .6f);
    s.Colors[ImGuiCol_CheckMark] = s.Colors[ImGuiCol_SliderGrab] = rgb(dark ? 0xC4A9FF : 0x7962AA);
    s.Colors[ImGuiCol_SliderGrabActive] = rgb(0xB69DDD);
    s.Colors[ImGuiCol_Separator] = s.Colors[ImGuiCol_Border];
    s.Colors[ImGuiCol_ScrollbarBg] = rgb(0, 0);
    s.Colors[ImGuiCol_ScrollbarGrab] = rgb(0x9783C5, .35f);
    s.Colors[ImGuiCol_ScrollbarGrabHovered] = rgb(0x9783C5, .55f);
    s.Colors[ImGuiCol_ScrollbarGrabActive] = rgb(0x9783C5, .8f);
    s.WindowRounding = 20 * density;
    s.ChildRounding = s.FrameRounding = s.PopupRounding = 9 * density;
    s.WindowPadding = ImVec2(0, 0);
    s.FramePadding = ImVec2(9 * density, 7 * density);
    s.ItemSpacing = ImVec2(10 * density, 9 * density);
    s.ItemInnerSpacing = ImVec2(6 * density, 5 * density);
    s.ScrollbarSize = 8 * density;
    s.WindowBorderSize = 0;
    s.FrameBorderSize = 0;
    s.GrabMinSize = 22 * density;
}
void CardTitle(const char* title) { ImGui::TextUnformatted(title); menu::Divider(); }
void Metric(const char* label, const char* value) {
    ImGui::TextDisabled("%s", label); ImGui::SameLine(); ImGui::TextWrapped("%s", value);
}
void Milliseconds(const char* label, float value) { char text[48]; std::snprintf(text,sizeof(text),"%.3f ms",value);Metric(label,text); }
bool Toggle(const char* label, bool* value) {
    ImGui::PushID(label);
    float width = menu::ContentWidth(), height = ImGui::GetFontSize() * 2.0f;
    ImVec2 at = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton("##switch",ImVec2(width,height));
#ifdef IMGUI_ENABLE_TEST_ENGINE
    ImGuiContext& g = *ImGui::GetCurrentContext();
    IMGUI_TEST_ENGINE_ITEM_INFO(ImGui::GetItemID(), label, ImGuiItemStatusFlags_Checkable | (*value ? ImGuiItemStatusFlags_Checked : 0));
#endif
    if (pressed) *value = !*value;
    const bool disabled = (ImGui::GetCurrentContext()->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;
    ImDrawList* d = ImGui::GetWindowDrawList();
    const float scale = disabled ? .45f : 1.0f;
    const float room=std::max(1.0f,width-height*1.15f);
    const float textWidth=ImGui::CalcTextSize(label).x;
    const float textSize=ImGui::GetFontSize()*std::min(1.0f,room/std::max(1.0f,textWidth));
    d->AddText(ImGui::GetFont(),textSize,ImVec2(at.x,at.y+(height-textSize)*.5f),ImGui::GetColorU32(ImGuiCol_Text,scale),label);
    const float h=height*.55f,w=h*1.85f,x=at.x+width-w,y=at.y+(height-h)*.5f;
    d->AddRectFilled(ImVec2(x,y),ImVec2(x+w,y+h),ImGui::GetColorU32(*value?ImGuiCol_SliderGrab:ImGuiCol_FrameBgHovered,scale),h*.5f);
    d->AddCircleFilled(ImVec2(x+h*.5f+(*value?(w-h):0),y+h*.5f),h*.35f,ImGui::GetColorU32(ImVec4(1,1,1,scale)),20);
    ImGui::PopID(); return pressed;
}
bool Button(const char* label, menu::PillStyle kind=menu::PillStyle::kTinted) {
    return menu::PillButton(label,ImVec2(menu::ContentWidth(),ImGui::GetFontSize()*2.35f),kind);
}
void RestartHint(int lang) { menu::Footnote(L(lang,"以下选项在下次启动检测时生效；当前运行保持不变。","These choices apply on the next start; the current session stays unchanged.")); }
Result Home(State& state, Settings& s, const Runtime& r) {
    Result out;
    const int l=s.language;
    menu::BeginCard();CardTitle(L(l,"快捷操作","Quick actions","Быстрые действия"));
    out.changed |= Toggle(L(l,"启用辅助","Enable assist","Включить помощь"),&s.assistEnabled);
    if (!r.helperConnected) menu::Footnote(L(l,"触控通道未连接：可显示检测结果，但无法执行辅助触控。","Touch helper offline: detections work, touch assistance is unavailable."));
    if(Button(L(l,"模型与导入","Models & import","Модели")))out.action=Action::OpenModels;
    if(Button(L(l,"保存配置","Save settings","Сохранить")))out.action=Action::Save;
    menu::EndCard();
    menu::BeginCard();CardTitle(L(l,"实时状态","Live status","Статус"));
    Metric(L(l,"检测状态","Detection"),r.running?L(l,"运行中","Running","Работает"):L(l,"未运行","Stopped","Остановлено"));
    Metric(L(l,"当前模型","Model"),r.colourDetection?L(l,"颜色检测","Colour detector"):r.modelName.c_str());
    Metric(L(l,"计算后端","Backend"),r.backend.c_str());
    char text[96];std::snprintf(text,sizeof(text),"%d / %.1f Hz",r.targets,r.detectionFps);Metric(L(l,"目标 / 检测率","Targets / rate"),text);
    Milliseconds(L(l,"结果帧龄","Frame age"),r.frameAgeMs);
    Metric(L(l,"触控连接","Touch helper"),r.touchStatus.c_str());
    menu::EndCard();
    menu::BeginCard();CardTitle(L(l,"悬浮窗口","Floating window","Плавающее окно"));
    out.changed |= Toggle(L(l,"深色主题","Dark theme","Тёмная тема"),&s.overlayDark);
    out.changed |= Toggle(L(l,"固定窗口位置","Lock window position"),&s.overlayLocked);
    ImGui::BeginDisabled(s.streamerMode);
    out.changed |= menu::Slider(L(l,"窗口比例","Window scale"),&s.overlayScale,.75f,1.35f,"%.2f");
    ImGui::EndDisabled();
    out.changed |= menu::Slider(L(l,"面板不透明度","Panel opacity"),&s.overlayOpacity,.65f,1.0f,"%.2f");
    ImGui::BeginDisabled(s.streamerMode);
    if(Button(L(l,"重置窗口位置","Reset window position"))){s.overlayX=s.overlayY=-1;out.changed=true;Notice(state,L(l,"已重置窗口位置","Window position reset"));}
    ImGui::EndDisabled();
    out.changed |= Toggle(L(l,"防录屏模式","Streamer mode","Режим стримера"),&s.streamerMode);
    menu::Footnote(L(l,"点窗口外收起；长按悬浮球停止。防录屏模式保留不可见的悬浮球入口。","Tap outside to close; hold the floating button to stop. Streamer mode keeps an invisible button."));
    menu::EndCard();
    menu::BeginCard();CardTitle(L(l,"音量键控制悬浮窗","Volume keys for the overlay","Клавиши громкости"));
    out.changed |= Toggle(L(l,"音量加弹出面板，音量减关闭悬浮窗","Volume up opens menu, volume down hides overlay"),&s.overlayVolumeSwitch);
    ImGui::BeginDisabled(!s.overlayVolumeSwitch);
    const char* edges[]={L(l,"按下时","On press"),L(l,"松开时","On release")};
    out.changed |= menu::Choice(L(l,"响应时机","When"),&s.overlayVolumeEdge,edges,2);
    ImGui::EndDisabled();
    menu::Footnote(L(l,"按键由触控通道读取，游戏在前台也可用；同时按住两个音量键仍是取回触屏的退出方式。","The touch helper reads the keys, so it works over the game; holding both keys still takes the touchscreen back."));
    menu::EndCard();return out;
}
Result Visuals(Settings& s) {
    Result out;int l=s.language;
    menu::BeginCard();CardTitle(L(l,"绘制内容","Overlay visuals","Отображение"));
    out.changed |= Toggle(L(l,"目标方框","Target boxes"),&s.showBoxes);
    out.changed |= Toggle(L(l,"置信度标签","Confidence labels"),&s.showLabels);
    out.changed |= Toggle(L(l,"瞄准点标记","Aim-point marker"),&s.showAimPoint);
    out.changed |= Toggle(L(l,"最近目标连线","Nearest-target line"),&s.showSnapLine);
    if(s.showSnapLine){const char* starts[]={L(l,"准星","Crosshair"),L(l,"屏幕顶部","Screen top"),L(l,"屏幕底部","Screen bottom")};out.changed |= menu::Choice(L(l,"连线起点","Line origin"),&s.snapLineFrom,starts,3);}
    out.changed |= Toggle(L(l,"显示目标数量","Target count"),&s.showCount);
    out.changed |= Toggle(L(l,"显示性能读数","Performance readout"),&s.showPerformance);
    menu::EndCard();
    menu::BeginCard();CardTitle(L(l,"颜色与范围","Colour & guides"));
    ImGui::BeginDisabled(s.streamerMode);
    out.changed |= ImGui::ColorEdit3(L(l,"方框颜色","Box colour"),s.boxColor,ImGuiColorEditFlags_NoInputs);
    ImGui::EndDisabled();
    if(s.streamerMode)menu::Footnote(L(l,"退出防录屏模式后可打开颜色面板。","Leave streamer mode before opening the colour picker."));
    out.changed |= menu::SliderInt(L(l,"线条粗细","Line thickness"),&s.boxThickness,1,6,"%d px");
    out.changed |= Toggle(L(l,"检测区域","Detection area"),&s.showDetectionArea);
    out.changed |= Toggle(L(l,"辅助范围","Assist reach"),&s.showAimReach);
    out.changed |= Toggle(L(l,"触控区域提示","Touch-area guide"),&s.showAnchor);
    if(s.showAnchor)out.changed |= menu::Slider(L(l,"触控区域透明度","Touch-area opacity"),&s.anchorOpacity,.1f,1.0f,"%.2f");
    menu::EndCard();return out;
}
Result Detection(Settings& s,const Runtime& r) {
    Result out;int l=s.language;
    menu::BeginCard();CardTitle(L(l,"当前检测器","Current detector"));
    Metric(L(l,"运行模式","Active mode"),r.colourDetection?L(l,"颜色检测","Colour detector"):L(l,"模型检测","Model detector"));
    Metric(L(l,"模型","Model"),r.modelName.c_str());
    char size[80];std::snprintf(size,sizeof(size),"%d x %d / %d classes",r.inputSize,r.inputSize,r.classes);Metric(L(l,"输入 / 类别","Input / classes"),size);
    if(Button(L(l,"打开模型管理","Manage models")))out.action=Action::OpenModels;
    const char* modes[]={L(l,"模型检测","Model"),L(l,"颜色检测","Colour")};
    out.changed |= menu::Choice(L(l,"下次启动模式","Next-start mode"),&s.detector,modes,2);RestartHint(l);menu::EndCard();
    menu::BeginCard();CardTitle(L(l,"检测参数","Detection parameters"));
    out.changed |= menu::Slider(L(l,"检测置信度","Detection confidence"),&s.confidence,.1f,.95f,"%.2f");
    out.changed |= menu::Slider(L(l,"检测区域半径","Detection radius"),&s.detectionZoneRadius,100,650,"%.0f px");
    menu::Footnote(L(l,"Root 采集的裁剪范围可能需要重启检测后更新。","Root capture crop changes may require restarting detection."));menu::EndCard();
    menu::BeginCard();CardTitle(L(l,"颜色检测设置","Colour detection"));
    Metric(L(l,"学习状态","Learned colour"),s.colourLearned?L(l,"已学习","Ready"):L(l,"未学习","Not learned"));
    ImGui::BeginDisabled(!r.colourDetection || s.streamerMode);
    if(Button(L(l,"从屏幕取色","Pick from screen")))out.action=Action::LearnColour;
    ImGui::EndDisabled();
    if(!r.colourDetection)menu::Footnote(L(l,"先选择颜色检测并重新启动，再从屏幕取色。","Select Colour and restart before picking from screen."));
    if(s.streamerMode)menu::Footnote(L(l,"防录屏模式下不能打开取色工具。","Colour picking is disabled in streamer mode."));
    out.changed |= menu::Slider(L(l,"色相","Hue"),&s.colourHue,0,359,"%.0f deg");
    out.changed |= menu::Slider(L(l,"色相容差","Hue tolerance"),&s.colourTolerance,4,40,"%.0f deg");
    out.changed |= menu::Slider(L(l,"最低饱和度","Min saturation"),&s.colourSaturation,.1f,1.0f,"%.2f");
    out.changed |= menu::Slider(L(l,"最低亮度","Min brightness"),&s.colourValue,.1f,1.0f,"%.2f");
    out.changed |= menu::Slider(L(l,"最小目标高度","Min target height"),&s.colourMinHeight,10,300,"%.0f px");
    menu::EndCard();return out;
}
Result Aim(Settings& s,const Runtime& r) {
    Result out;int l=s.language;
    menu::BeginCard();CardTitle(L(l,"辅助控制","Assist control"));
    out.changed |= Toggle(L(l,"启用辅助","Enable assist"),&s.assistEnabled);Metric(L(l,"触控状态","Touch status"),r.touchStatus.c_str());
    const char* zones[]={L(l,"头部","Head"),L(l,"胸部","Chest"),L(l,"中心","Centre")};out.changed |= menu::Choice(L(l,"目标部位","Aim zone"),&s.aimZone,zones,3);
    out.changed |= menu::Slider(L(l,"辅助强度","Strength"),&s.aimStrength,0,1,"%.2f");
    out.changed |= menu::Slider(L(l,"辅助半径","Assist radius"),&s.aimFovRadius,50,650,"%.0f px");
    // Which target to take is not offered as a choice any more: the controller decides it from what it can measure and
    // the player cannot see (see switchPolicyFor). The line below says so rather than leaving the player wondering
    // where the option went.
    Metric(L(l,"目标选择","Target pick"),L(l,"自动：距离、可信度、确认次数、目标大小","Automatic: distance, certainty, sightings, size"));
    menu::Footnote(L(l,"目标选择已内置最优策略，不再提供手动选项。","Target selection is built in; there is no manual choice."));
    const char* landing[]={L(l,"持续跟随","Keep following"),L(l,"仅修正一次","One correction")};out.changed |= menu::Choice(L(l,"到达目标后","After landing"),&s.aimAfterLanding,landing,2);menu::EndCard();
    menu::BeginCard();CardTitle(L(l,"控制器调节","Controller tuning"));
    out.changed |= Toggle(L(l,"自动调节控制器","Automatic PID tuning"),&s.aimAutoTune);
    ImGui::BeginDisabled(s.aimAutoTune);
    out.changed |= menu::Slider(L(l,"积分占比","Integral share"),&s.aimIntegralShare,0,1,"%.2f");
    out.changed |= menu::Slider(L(l,"微分制动","Derivative damping"),&s.aimDerivativeShare,0,20,"%.2f");ImGui::EndDisabled();
    menu::EndCard();
    menu::BeginCard();CardTitle(L(l,"距离与校准","Distance & calibration"));
    out.changed |= menu::Slider(L(l,"远距离高度阈值","Far target height"),&s.aimFarHeightPx,10,200,"%.0f px");
    out.changed |= menu::Slider(L(l,"近距离高度阈值","Near target height"),&s.aimNearHeightPx,20,600,"%.0f px");
    out.changed |= menu::Slider(L(l,"远距离头部位置","Far head position"),&s.aimFarHeadPosition,0,1,"%.2f");
    out.changed |= Toggle(L(l,"自动校准相机响应","Auto-calibrate camera"),&s.autoCalibrate);
    out.changed |= menu::Slider(L(l,"场景响应增益","Scene gain"),&s.sceneGain,.1f,8,"%.2f");
    out.changed |= menu::Slider(L(l,"触控响应延迟","Actuation delay"),&s.actuationDelayMs,0,250,"%.0f ms");
    out.changed |= Toggle(L(l,"反转垂直方向","Invert Y"),&s.invertY);
    char learned[120];std::snprintf(learned,sizeof(learned),"X %.2f / Y %.2f / %.1f ms / %.0f%%",s.learnedGainX,s.learnedGainY,s.learnedDelayMs,s.learnedConfidence*100);
    Metric(L(l,"历史校准","Learned response"),learned);menu::EndCard();return out;
}
Result Touch(Settings& s,const Runtime& r) {
    Result out;int l=s.language;
    menu::BeginCard();CardTitle(L(l,"触控连接","Touch connection"));Metric(L(l,"当前状态","Current status"),r.touchStatus.c_str());
    Metric(L(l,"触控手指","Assist finger"),r.fingerDown?L(l,"按下","Down"):L(l,"抬起","Up"));
    if(Button(L(l,"触控权限与测试","Touch permissions & test")))out.action=Action::OpenTouch;
    const char* routes[]={L(l,"自动","Automatic"),"Shizuku","Root"};out.changed |= menu::Choice(L(l,"下次触控通道","Next-start touch route"),&s.touchBackend,routes,3);RestartHint(l);menu::EndCard();
    menu::BeginCard();CardTitle(L(l,"辅助触控区域","Assist touch area"));
    ImGui::BeginDisabled(s.streamerMode);if(Button(L(l,"拖动编辑区域","Edit area on screen")))out.action=Action::EditTouchArea;ImGui::EndDisabled();
    if(s.streamerMode)menu::Footnote(L(l,"防录屏模式下区域编辑已禁用。","Area editor is disabled in streamer mode."));
    if(Button(L(l,"重置触控区域","Reset touch area")))out.action=Action::ResetTouchArea;
    out.changed |= menu::Slider(L(l,"横向位置","Anchor X"),&s.anchorX,.05f,.95f,"%.2f");
    out.changed |= menu::Slider(L(l,"纵向位置","Anchor Y"),&s.anchorY,.05f,.95f,"%.2f");
    out.changed |= menu::Slider(L(l,"触控区域半径","Anchor radius"),&s.anchorRadius,50,500,"%.0f px");
    out.changed |= Toggle(L(l,"显示触控区域","Show touch area"),&s.showAnchor);
    out.changed |= menu::Slider(L(l,"区域提示透明度","Guide opacity"),&s.anchorOpacity,.1f,1,"%.2f");menu::EndCard();return out;
}
Result Performance(Settings& s,const Runtime& r) {
    Result out;int l=s.language;
    menu::BeginCard();CardTitle(L(l,"实时性能","Live performance"));Metric(L(l,"计算后端","Backend"),r.backend.c_str());
    char fps[64];std::snprintf(fps,sizeof(fps),"%.1f Hz / %.1f FPS",r.detectionFps,r.renderFps);Metric(L(l,"检测 / 悬浮渲染","Detection / rendering"),fps);
    Milliseconds(L(l,"结果帧龄","Frame age"),r.frameAgeMs);Milliseconds(L(l,"运行时推理","Runtime inference"),r.inferenceMs);
    Milliseconds(L(l,"采集等待","Capture wait"),r.captureWaitMs);Milliseconds(L(l,"预处理","Preprocessing"),r.preprocessMs);
    Milliseconds(L(l,"输入排队","Input queue"),r.queueMs);Milliseconds(L(l,"结果等待","Result wait"),r.resultWaitMs);
    Milliseconds(L(l,"解码","Decode"),r.decodeMs);Milliseconds(L(l,"跟踪更新","Tracking"),r.trackingMs);Milliseconds(L(l,"回调","Observer"),r.observerMs);
    Milliseconds(L(l,"Root 抓帧","Root capture"),r.captureGrabMs);
    char frames[64];std::snprintf(frames,sizeof(frames),"%llu",r.replacedFrames);Metric(L(l,"替换的采集帧","Replaced captures"),frames);
    if(!r.backendNote.empty())menu::Footnote(r.backendNote.c_str());menu::EndCard();
    menu::BeginCard();CardTitle(L(l,"显示选项","Readout options"));out.changed |= Toggle(L(l,"游戏内显示性能","Show in-game readout"),&s.showPerformance);
    menu::Footnote(L(l,"这里显示真实流水线统计，不以悬浮窗帧率冒充模型推理速度。","These are pipeline measurements, not UI FPS presented as model speed."));menu::EndCard();return out;
}
Result System(State& state,Settings& s,const Runtime& r) {
    Result out;int l=s.language;
    menu::BeginCard();CardTitle(L(l,"软件与权限","App & permissions"));Metric("AimBuddy",r.version.c_str());Metric(L(l,"当前采集通道","Active capture"),r.captureRoute.c_str());
    if(Button(L(l,"返回软件主页","Open app")))out.action=Action::OpenHome;
    if(Button(L(l,"全部设置与更新","Settings & updates")))out.action=Action::OpenSettings;
    const char* capture[]={L(l,"自动","Automatic"),"MediaProjection","Root"};out.changed |= menu::Choice(L(l,"下次采集通道","Next-start capture"),&s.captureBackend,capture,3);RestartHint(l);
    const char* languages[]={"English","简体中文","Русский"};out.changed |= menu::Choice(L(l,"语言","Language","Язык"),&s.language,languages,3);menu::EndCard();
    menu::BeginCard();CardTitle(L(l,"恢复与退出","Reset & stop"));
    static double armedUntil=0;
    ImGui::BeginDisabled(s.streamerMode);
    if(Button(ImGui::GetTime()<armedUntil?L(l,"再次点击确认恢复默认","Confirm reset defaults"):L(l,"恢复默认设置","Reset defaults"),menu::PillStyle::kDanger)) {
        if(ImGui::GetTime()<armedUntil){s=s.resetKeepingLanguage();out.changed=true;armedUntil=0;Notice(state,L(l,"已恢复默认；启动模式下次生效","Defaults restored; session choices apply next start"));}
        else armedUntil=ImGui::GetTime()+4;
    }
    ImGui::EndDisabled();
    if(s.streamerMode)menu::Footnote(L(l,"退出防录屏模式后可恢复默认配置。","Leave streamer mode before resetting settings."));
    if(Button(L(l,"停止服务","Stop service","Остановить"),menu::PillStyle::kDanger))out.action=Action::Stop;
    menu::Footnote(L(l,"本面板仅连接软件已有功能，不提供雷达、物资或游戏内存读取。","Only implemented app features are connected; no radar, loot or game-memory features."));
    menu::Footnote("UI: 起源UI · @Hackercracking / integration: AimBuddy");menu::EndCard();return out;
}
} // namespace

const char* PageTitle(Page page,int lang) {
    static const char* zh[]={"主页","绘制","检测","辅助","触控","性能","系统"};
    static const char* en[]={"Home","Visuals","Detect","Assist","Touch","Stats","System"};
    static const char* ru[]={"Главная","Экран","Модель","Помощь","Касания","Замеры","Система"};
    int i=std::clamp(static_cast<int>(page),0,6);return lang==1?zh[i]:(lang==2?ru[i]:en[i]);
}
void Notice(State& state,const char* text){state.notice=text;state.noticeUntil=ImGui::GetTime()+3;}
ImVec2 WindowSize(const ImVec2& v,float density,float scale) {
    const float d=std::clamp(density,.75f,4.0f),k=std::clamp(scale,.75f,1.35f);
    const float margin=std::min(12*d,std::min(v.x,v.y)*.03f);
    return {std::max(1.0f,std::min(650*d*k,v.x-2*margin)),std::max(1.0f,std::min(510*d*k,v.y-2*margin))};
}
ImVec2 WindowPosition(const Settings& s,const ImVec2& v,const ImVec2& size,const ImVec2& fallback) {
    const float x=s.overlayX>=0?s.overlayX*std::max(0.0f,v.x-size.x):fallback.x;
    const float y=s.overlayY>=0?s.overlayY*std::max(0.0f,v.y-size.y):fallback.y;
    return {std::clamp(x,0.0f,std::max(0.0f,v.x-size.x)),std::clamp(y,0.0f,std::max(0.0f,v.y-size.y))};
}
Result Draw(State& state,Settings& s,const Runtime& r,const ImVec2& viewport,float density,const ImVec2& fallback, float& pendingScroll) {
    const ImGuiStyle saved=ImGui::GetStyle();
    const ImVec2 size=WindowSize(viewport,density,s.overlayScale);
    const float u=std::clamp(std::max(size.x/650.0f,density*.85f),.7f,3.0f);
    palette(s.overlayDark,u);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha,s.overlayOpacity);
    ImGui::PushFont(nullptr,std::clamp(13.6f*u,12.0f,38.0f));
    ImVec2 pos=WindowPosition(s,viewport,size,fallback);
    ImGui::SetNextWindowPos(pos,ImGuiCond_Always);ImGui::SetNextWindowSize(size,ImGuiCond_Always);
    ImGui::Begin("##OriginWindow",nullptr,ImGuiWindowFlags_NoDecoration|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoScrollWithMouse|ImGuiWindowFlags_NoScrollbar);
    Result result;result.bounds=ImVec4(pos.x,pos.y,pos.x+size.x,pos.y+size.y);
    ImDrawList* draw=ImGui::GetWindowDrawList();
    const float side=std::min(92*u,size.x*.23f),header=49*u,footer=43*u;
    draw->AddRectFilled(pos,ImVec2(pos.x+side,pos.y+size.y),ImGui::GetColorU32(rgb(s.overlayDark?0x2E3048:0xEAE3F5,.85f)),18*u,ImDrawFlags_RoundCornersLeft);
    draw->AddLine(ImVec2(pos.x+side,pos.y+8*u),ImVec2(pos.x+side,pos.y+size.y-8*u),ImGui::GetColorU32(ImGuiCol_Border));
    draw->AddRect(pos,ImVec2(pos.x+size.x,pos.y+size.y),ImGui::GetColorU32(ImGuiCol_Border),18*u);
    ImGui::SetCursorScreenPos(ImVec2(pos.x+side+12*u,pos.y+6*u));
    ImGui::InvisibleButton("##move",ImVec2(std::max(1.0f,size.x-side-58*u),header-10*u));
    if(ImGui::IsItemActive()&&!s.overlayLocked&&!s.streamerMode&&ImGui::IsMouseDragging(0)) {
        const ImVec2 delta=ImGui::GetIO().MouseDelta;
        s.overlayX=std::clamp((pos.x+delta.x)/std::max(1.0f,viewport.x-size.x),0.0f,1.0f);
        s.overlayY=std::clamp((pos.y+delta.y)/std::max(1.0f,viewport.y-size.y),0.0f,1.0f);
        result.changed=true;
    }
    draw->AddText(ImVec2(pos.x+side+16*u,pos.y+14*u),ImGui::GetColorU32(ImGuiCol_Text),"AimBuddy / 起源");
    ImGui::SetCursorScreenPos(ImVec2(pos.x+size.x-42*u,pos.y+8*u));
    if(ImGui::Button("X",ImVec2(31*u,30*u)))result.open=false;
    const float pitch=std::min(50*u,(size.y-91*u)/7.0f);
    for(int i=0;i<7;++i){
        ImGui::PushID(i);ImGui::SetCursorScreenPos(ImVec2(pos.x+7*u,pos.y+12*u+pitch*i));
        bool selected=static_cast<int>(state.page)==i;
        if(selected)ImGui::PushStyleColor(ImGuiCol_Button,ImGui::GetStyle().Colors[ImGuiCol_Header]);
        if(ImGui::Button(PageTitle(static_cast<Page>(i),s.language),ImVec2(side-14*u,pitch-6*u)))state.page=static_cast<Page>(i);
        if(selected)ImGui::PopStyleColor();ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(ImVec2(pos.x+8*u,pos.y+size.y-58*u));
    if(ImGui::Button(s.overlayDark?"Light":"Dark",ImVec2(side-16*u,37*u))){s.overlayDark=!s.overlayDark;result.changed=true;}
    ImGui::SetCursorScreenPos(ImVec2(pos.x+side+12*u,pos.y+header));
    ImGui::PushID(static_cast<int>(state.page));
    ImGui::BeginChild("##page",ImVec2(size.x-side-24*u,std::max(30.0f,size.y-header-footer)),false,ImGuiWindowFlags_AlwaysVerticalScrollbar);
    ImVec2 childPos=ImGui::GetWindowPos(),childSize=ImGui::GetWindowSize();
    result.scrollArea=ImVec4(childPos.x,childPos.y,childPos.x+childSize.x-ImGui::GetStyle().ScrollbarSize-ImGui::GetFontSize(),childPos.y+childSize.y);
    Result page;
    switch(state.page){case Page::Home:page=Home(state,s,r);break;case Page::Visuals:page=Visuals(s);break;case Page::Detection:page=Detection(s,r);break;case Page::Aim:page=Aim(s,r);break;case Page::Touch:page=Touch(s,r);break;case Page::Performance:page=Performance(s,r);break;case Page::System:page=System(state,s,r);break;default:break;}
    result.changed |= page.changed;if(page.action!=Action::None)result.action=page.action;
    if(pendingScroll != 0.0f) {
        ImGui::SetScrollY(ImGui::GetScrollY() + pendingScroll);
        pendingScroll=0.0f;
    }
    if(ImGui::IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopup))result.scrollArea=ImVec4(0,0,0,0);
    ImGui::Dummy(ImVec2(1,5*u));ImGui::EndChild();ImGui::PopID();
    ImGui::SetCursorScreenPos(ImVec2(pos.x+side+14*u,pos.y+size.y-footer+5*u));
    const bool notice=ImGui::GetTime()<state.noticeUntil;
    ImGui::TextDisabled("%s",notice?state.notice.c_str():L(s.language,"起源UI · @Hackercracking  |  点击外部收起","Origin UI · @Hackercracking  |  Tap outside to close"));
    ImGui::End();ImGui::PopFont();ImGui::PopStyleVar();ImGui::GetStyle()=saved;return result;
}
} // namespace aimbuddy::origin
