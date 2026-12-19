// The menus' translations (lang.h). lang_pt.inc: {"English", "Português"} pairs, as the sentences are drawn; %s, %d, %.1f
// and the like stand for any words there, in the same order in both (%1$s, %2$s... in the second for another order).
// tools/ui_strings.py --check lists sentences changed in the code since. (test) LARECOMP_LOG_TR=1 logs each sentence drawn without one.
#include "lang.h"

#include <SDL3/SDL.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

#include "../settings.h"

struct Pair { const char *en, *to; };
static const Pair k_pt[] = {
#include "lang_pt.inc"
};

// The language now: 0 English, 1 Brazilian Portuguese (Settings: Menu language; Auto: the game's text language when it's
// Portuguese, else the system's)
static int lang_now(void) {
    if (g_settings.menu_language != MENU_LANG_AUTO) return g_settings.menu_language == MENU_LANG_PT_BR;
    static int sys = -1;
    if (sys < 0) {
        sys = 0;
        int n = 0;
        SDL_Locale **l = SDL_GetPreferredLocales(&n);
        if (l && n > 0 && l[0]->language && !strcmp(l[0]->language, "pt")) sys = 1;
        SDL_free(l);
    }
    return sys || !strcmp(g_language_codes[g_settings.language > 0 && g_settings.language < N_LANGUAGES ? g_settings.language : 0], "pt");
}

// The length of a printf conversion at p ("%d", "%.1f", "%1$s"; 0: none, "%%" is a sign of its own)
static int conversion(const char *p) {
    if (*p != '%' || p[1] == '%') return 0;
    const char *q = p + 1;
    while (*q && strchr("0123456789.$-+#lzh", *q)) q++;
    return *q && strchr("sdiuxXfgcpe", *q) ? (int)(q - p) + 1 : 0;
}

// A pair with values: the words between them
struct Pattern { std::vector<std::string> words; const char *to; };
static std::string plain(const char *s, const char *e) {  // ("%%" is one sign)
    std::string o;
    for (; s < e; s++) {
        o += *s;
        if (*s == '%' && s + 1 < e && s[1] == '%') s++;
    }
    return o;
}

static std::unordered_map<std::string, const char *> g_exact;
static std::vector<Pattern> g_patterns;
static void load(void) {
    for (const Pair &p : k_pt) {
        Pattern pat;
        const char *from = p.en;
        for (const char *c = p.en; *c;) {
            int n = conversion(c);
            if (n) pat.words.push_back(plain(from, c)), c += n, from = c;
            else c += *c == '%' && c[1] == '%' ? 2 : 1;
        }
        pat.words.push_back(plain(from, from + strlen(from)));
        pat.to = p.to;
        if (pat.words.size() == 1) g_exact[pat.words[0]] = p.to;
        else g_patterns.push_back(pat);
    }
    // (the one with the most words of its own first)
    auto words = [](const Pattern &p) { size_t n = 0; for (const std::string &w : p.words) n += w.size(); return n; };
    std::stable_sort(g_patterns.begin(), g_patterns.end(), [&](const Pattern &a, const Pattern &b) { return words(a) > words(b); });
}

static bool translate(const std::string &s, std::string &out, int depth);
static bool by_pattern(const std::string &s, const Pattern &p, std::string &out, int depth) {
    const std::string &first = p.words.front(), &last = p.words.back();
    size_t letters = 0;
    for (const std::string &w : p.words) letters += w.size();
    if (letters < 4 || s.size() < first.size() + last.size() || s.compare(0, first.size(), first) ||
        s.compare(s.size() - last.size(), last.size(), last))
        return false;
    std::vector<std::string> val;
    size_t at = first.size(), end = s.size() - last.size();
    for (size_t i = 1; i < p.words.size(); i++) {
        size_t to = i + 1 == p.words.size() ? end : s.find(p.words[i], at);
        if (to == std::string::npos || to > end || to < at) return false;
        val.push_back(s.substr(at, to - at));
        // (a value is on its line, but for one that ends the sentence: what's added below an explanation)
        if (val.back().find('\n') != std::string::npos && !(i + 1 == p.words.size() && last.empty())) return false;
        at = to + p.words[i].size();
    }
    out.clear();
    size_t next = 0;
    for (const char *c = p.to; *c;) {
        int n = conversion(c);
        if (!n) {
            out += *c;
            c += *c == '%' && c[1] == '%' ? 2 : 1;
            continue;
        }
        size_t k = strchr(std::string(c, n).c_str(), '$') ? (size_t)atoi(c + 1) - 1 : next++;
        std::string v;
        if (k < val.size()) out += depth < 3 && translate(val[k], v, depth + 1) ? v : val[k];
        c += n;
    }
    return true;
}
static bool translate(const std::string &s, std::string &out, int depth) {
    auto it = g_exact.find(s);
    if (it != g_exact.end()) { out = plain(it->second, it->second + strlen(it->second)); return true; }
    for (const Pattern &p : g_patterns)
        if (by_pattern(s, p, out, depth)) return true;
    // (a list put together line by line: each of its lines)
    if (depth || s.find('\n') == std::string::npos) return false;
    std::string all, one;
    bool any = false;
    for (size_t at = 0; at <= s.size();) {
        size_t nl = s.find('\n', at);
        std::string line = s.substr(at, nl == std::string::npos ? nl : nl - at);
        bool found = !line.empty() && translate(line, one, depth + 1);
        any |= found, all += found ? one : line;
        if (nl == std::string::npos) break;
        all += '\n', at = nl + 1;
    }
    if (any) out = all;
    return any;
}

extern "C" const char *tr(const char *s) {
    if (!s || !*s || !lang_now()) return s;
    static bool loaded;
    if (!loaded) loaded = true, load();
    static std::unordered_map<std::string, std::string> done;  // (the UI's thread alone draws)
    if (done.size() > 4096) done.clear();
    auto it = done.find(s);
    if (it != done.end()) return it->second.c_str();
    static std::unordered_map<std::string, int> ours;  // (what tr gave: drawn after it was measured or cut)
    std::string key = s, out;
    if (ours.count(key)) return s;
    if (translate(key, out, 0)) {
        if (ours.size() > 4096) ours.clear();
        ours[out] = 1;
    } else {
        out = key;
        static int log = -1;
        if (log < 0) log = getenv("LARECOMP_LOG_TR") != NULL;
        bool word = false;
        for (const char *c = s; *c && c[1]; c++) word |= isalpha((unsigned char)*c) && isalpha((unsigned char)c[1]);
        if (log && word) {
            std::string one;
            for (char c : key) one += c == '\n' ? std::string("\\n") : std::string(1, c);
            fprintf(stderr, "[tr] no translation: %s\n", one.c_str());
        }
    }
    return done.emplace(key, out).first->second.c_str();
}

namespace tx {
#define FORMATTED(buf) char buf[4096]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap)
void Text(const char *fmt, ...) { FORMATTED(b); ImGui::TextUnformatted(tr(b)); }
void TextDisabled(const char *fmt, ...) {
    FORMATTED(b);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextUnformatted(tr(b));
    ImGui::PopStyleColor();
}
void TextWrapped(const char *fmt, ...) { FORMATTED(b); ImGui::TextWrapped("%s", tr(b)); }
void TextColored(const ImVec4 &col, const char *fmt, ...) { FORMATTED(b); ImGui::TextColored(col, "%s", tr(b)); }
void TextUnformatted(const char *s) { ImGui::TextUnformatted(tr(s)); }
static std::string item(const char *label) {  // (shown in the language, its ID the English's)
    const char *hash = strstr(label, "##");
    std::string words = hash ? std::string(label, hash) : label, to = tr(words.c_str());
    return to == words ? label : to + "###" + label;
}
bool Button(const char *label, const ImVec2 &size) { return ImGui::Button(item(label).c_str(), size); }
bool Selectable(const char *label, bool selected, ImGuiSelectableFlags flags, const ImVec2 &size) {
    return ImGui::Selectable(item(label).c_str(), selected, flags, size);
}
void SetItemTooltip(const char *fmt, ...) { FORMATTED(b); ImGui::SetItemTooltip("%s", tr(b)); }
ImVec2 CalcTextSize(const char *s, const char *end, bool hide, float wrap) {
    return end ? ImGui::CalcTextSize(s, end, hide, wrap) : ImGui::CalcTextSize(tr(s), NULL, hide, wrap);
}
}  // namespace tx
