// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// F1 > Video > "Vertex decoding" (GPU or CPU decode of the game's vertices): the whole option in one function that uses
// plain ImGui calls and the settings object only, so it can be called from any menu layout - one combo (setting
// "decode": 0 Auto, 1 GPU, 2 CPU), one button, one text line. The renderer (live_graphics.cpp decode_status) fills the
// DecodeUi: the text and whether SAGAS_GPU_DECODE pins the decoder; it reads measure_request once a frame.
#include <imgui.h>
#include <algorithm>
#include <string>
namespace nimbus::sagas {
struct DecodeUi {
 std::string info;          // what was measured and what is in use (decode_select.hpp DecodeSelect::describe)
 bool pinned=false;         // SAGAS_GPU_DECODE in the environment: the option is shown but disabled
 bool measure_request=false;  // the button was pressed
};
// S: any settings object with int get(key, default) and set(key, int).
template<class S>
inline void decode_option_ui(S& settings,DecodeUi& ui){
 int mode=std::clamp(settings.get("decode",0),0,2);
 ImGui::BeginDisabled(ui.pinned);
 if(ImGui::Combo("Vertex decoding",&mode,"Auto (measured at start-up)\0GPU\0CPU\0"))settings.set("decode",mode);
 if(ImGui::Button("Measure again"))ui.measure_request=true;
 ImGui::EndDisabled();
 ImGui::SameLine();ImGui::TextDisabled("(the game pauses for about a second)");
 if(!ui.info.empty())ImGui::TextWrapped("%s",ui.info.c_str());
}
}  // namespace nimbus::sagas
