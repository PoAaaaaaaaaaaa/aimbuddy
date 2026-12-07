#include <cstdio>
#include <cmath>
#include <map>
#include <string>
#include <vector>
#include <fstream>
#include <cstdlib>
#include "imgui/imgui.h"
#include "imgui/imgui_internal.h"
#include "renderer/origin_menu.h"

using namespace aimbuddy;
std::map<std::string,ImRect> items;
void ImGuiTestEngineHook_ItemAdd(ImGuiContext*, ImGuiID id,const ImRect& bb,const ImGuiLastItemData*) {
    items[std::to_string(id)]=bb;
}
void ImGuiTestEngineHook_ItemInfo(ImGuiContext*, ImGuiID id,const char* label,ImGuiItemStatusFlags) {
    auto it=items.find(std::to_string(id));if(it!=items.end()&&label)items[label]=it->second;
}
void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}
const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID) { return "test"; }
int failures=0;
#define CHECK(x) do{if(!(x)){printf("FAIL line %d: %s\n",__LINE__,#x);++failures;}}while(0)
origin::State state;
Settings settings;
origin::Runtime runtime;
float scroll=0;
float density=1.0f;
origin::Result frame(float x=-100,float y=-100,int mouse=-1) {
    auto& io=ImGui::GetIO();io.DeltaTime=1.f/60;
    if(mouse>=0) {io.AddMousePosEvent(x,y);io.AddMouseButtonEvent(0,mouse==1);}
    ImGui::NewFrame();
    auto result=origin::Draw(state,settings,runtime,io.DisplaySize,density,ImVec2(15,15),scroll);
    ImGui::Render();
    return result;
}
origin::Result click(const char* label) {
    auto it=items.find(label);CHECK(it!=items.end());if(it==items.end())return {};
    const auto p=it->second.GetCenter();
    frame(p.x,p.y,0);frame(p.x,p.y,1);return frame(p.x,p.y,0);
}
void exportMesh(const char* path) {
    const ImDrawData* data=ImGui::GetDrawData();
    std::ofstream f(path,std::ios::binary);
    int version=1,n=data->CmdListsCount;
    f.write(reinterpret_cast<char*>(&version),4);f.write(reinterpret_cast<char*>(&n),4);
    for(int i=0;i<n;++i){
        const auto* list=data->CmdLists[i];
        int vc=list->VtxBuffer.Size,ic=list->IdxBuffer.Size,cc=list->CmdBuffer.Size;
        f.write(reinterpret_cast<char*>(&vc),4);f.write(reinterpret_cast<char*>(&ic),4);f.write(reinterpret_cast<char*>(&cc),4);
        for(const auto& v:list->VtxBuffer){f.write(reinterpret_cast<const char*>(&v.pos),8);f.write(reinterpret_cast<const char*>(&v.uv),8);f.write(reinterpret_cast<const char*>(&v.col),4);}
        for(const auto idx:list->IdxBuffer){uint32_t v=idx;f.write(reinterpret_cast<char*>(&v),4);}
        for(const auto& c:list->CmdBuffer){f.write(reinterpret_cast<const char*>(&c.ClipRect),16);f.write(reinterpret_cast<const char*>(&c.ElemCount),4);f.write(reinterpret_cast<const char*>(&c.IdxOffset),4);f.write(reinterpret_cast<const char*>(&c.VtxOffset),4);}
    }
}
int main(){
    IMGUI_CHECKVERSION();ImGui::CreateContext();
    ImGui::GetCurrentContext()->TestEngineHookItems=true;
    auto& io=ImGui::GetIO();io.IniFilename=nullptr;io.DisplaySize=ImVec2(1000,800);io.Fonts->AddFontFromFileTTF("app/src/main/assets/fonts/OriginUI.ttf",17.0f,nullptr,io.Fonts->GetGlyphRangesChineseFull());
    unsigned char* tex=nullptr;int w,h;io.Fonts->GetTexDataAsRGBA32(&tex,&w,&h);io.Fonts->SetTexID(1);
    runtime.running=true;runtime.helperConnected=true;runtime.modelName="Model real";runtime.backend="NPU (QNN)";runtime.touchStatus="Connected";
    for(auto viewport:{ImVec2(1000,800),ImVec2(360,720),ImVec2(720,360),ImVec2(2560,1600),ImVec2(1080,2400),ImVec2(2400,1080)}) {
      io.DisplaySize=viewport;
      density=viewport.x>=1080?3.0f:1.0f;
      for(int i=0;i<7;++i){state.page=static_cast<origin::Page>(i);auto r=frame();r=frame();CHECK(r.bounds.x>=0 && r.bounds.y>=0);CHECK(r.bounds.z<=viewport.x && r.bounds.w<=viewport.y);CHECK(ImGui::GetDrawData()->TotalVtxCount>0);}
    }
    density=1.0f;
    io.DisplaySize=ImVec2(1000,800);state.page=origin::Page::Home;settings.language=0;frame();frame();
    auto r=click("Enable assist");CHECK(settings.assistEnabled);CHECK(r.changed);
    r=click("Models & import");CHECK(r.action==origin::Action::OpenModels);
    r=click("Save settings");CHECK(r.action==origin::Action::Save);
    state.page=origin::Page::Visuals;frame();frame();r=click("Target boxes");CHECK(!settings.showBoxes);CHECK(r.changed);
    state.page=origin::Page::Touch;frame();frame();r=click("Touch permissions & test");CHECK(r.action==origin::Action::OpenTouch);
    r=click("Edit area on screen");CHECK(r.action==origin::Action::EditTouchArea);
    r=click("Reset touch area");CHECK(r.action==origin::Action::ResetTouchArea);
    settings.streamerMode=true;frame();frame();r=click("Edit area on screen");CHECK(r.action==origin::Action::None);settings.streamerMode=false;
    state.page=origin::Page::System;frame();frame();r=click("Open app");CHECK(r.action==origin::Action::OpenHome);r=click("Settings & updates");CHECK(r.action==origin::Action::OpenSettings);
    scroll=10000;frame();frame();r=click("Stop service");CHECK(r.action==origin::Action::Stop);
    r=click("Reset defaults");CHECK(!r.changed);frame();r=click("Confirm reset defaults");CHECK(r.changed);CHECK(!settings.assistEnabled);
    state.page=origin::Page::Detection;runtime.colourDetection=true;frame();frame();scroll=10000;frame();frame();
    r=click("Pick from screen");CHECK(r.action==origin::Action::LearnColour);
    runtime.colourDetection=false;frame();frame();r=click("Pick from screen");CHECK(r.action==origin::Action::None);
    state.page=origin::Page::Home;frame();frame();r=click("Stats");CHECK(state.page==origin::Page::Performance);
    r=click("X");CHECK(!r.open);
    printf("Origin UI geometry, rendering and real bindings: %d failures\n",failures);
    const char* outputPath=std::getenv("AIMBUDDY_UI_OUTPUT");
    if(outputPath && *outputPath) {
    const std::string output(outputPath);
    io.DisplaySize=ImVec2(1000,800);settings=Settings{};settings.language=1;state=origin::State{};frame();frame();
    exportMesh((output+"/home.mesh").c_str());
    unsigned char* pixels=nullptr;int width=0,height=0;io.Fonts->GetTexDataAsRGBA32(&pixels,&width,&height);
    std::ofstream atlas(output+"/atlas.rgba",std::ios::binary);
    atlas.write(reinterpret_cast<char*>(&width),4);atlas.write(reinterpret_cast<char*>(&height),4);atlas.write(reinterpret_cast<char*>(pixels),width*height*4);atlas.close();
    settings.overlayDark=true;state.page=origin::Page::Performance;frame();frame();exportMesh((output+"/performance.mesh").c_str());
    }
    ImGui::DestroyContext();return failures?1:0;
}