// Reluxe's own menus in another language (runtime/ui/lang.mm, lang_pt.inc): translated as they're drawn, so the code's
// English stays what names rows, saves choices and goes into logs and reports. What has no translation stays English.
#pragma once
#include "imgui.h"

#ifdef __cplusplus
extern "C" {
#endif
// s in the menus' language: s itself in English, or when there's none. A sentence with values in it ("%d frames") is
// found by the words around them, and the values are looked up as well. Good until 4096 other sentences were asked for.
const char *tr(const char *s);
#ifdef __cplusplus
}

// ImGui's own text and buttons, through tr (an item keeps its English ID: "Voltar###Back")
namespace tx {
void Text(const char *fmt, ...) IM_FMTARGS(1);
void TextDisabled(const char *fmt, ...) IM_FMTARGS(1);
void TextWrapped(const char *fmt, ...) IM_FMTARGS(1);
void TextColored(const ImVec4 &col, const char *fmt, ...) IM_FMTARGS(2);
void TextUnformatted(const char *s);
bool Button(const char *label, const ImVec2 &size = ImVec2(0, 0));
bool Selectable(const char *label, bool selected = false, ImGuiSelectableFlags flags = 0, const ImVec2 &size = ImVec2(0, 0));
void SetItemTooltip(const char *fmt, ...) IM_FMTARGS(1);
ImVec2 CalcTextSize(const char *s, const char *end = NULL, bool hide_after_double_hash = false, float wrap = -1);
}  // namespace tx
#endif
