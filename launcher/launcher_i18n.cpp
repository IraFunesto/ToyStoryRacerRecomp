/* Toy Story Racer's launcher texts, in place of recomp-ui's
 * src/common/launcher_i18n.cpp (CMakeLists.txt swaps the file).
 *
 * recomp-ui picks one language when it is built; here the launcher follows
 * the game's: the Quick start "Language" option (its manifest marks it
 * ui_language), read live through psx_launcher_language(), so changing it in
 * the launcher changes the launcher at once. The texts are in
 * launcher_i18n.txt (tools/gen_launcher_i18n.py makes the table).
 *
 * TSR_I18N_DUMP=1: every English text without a translation is appended once
 * to launcher_i18n_missing.txt, to find the ones the table lacks. */
#include "launcher_i18n.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>

extern "C" const char* psx_launcher_language(void);
extern "C" int psx_launcher_language_option(char* package_id, char* feature_id,
                                            char* option_id, int capacity);

struct LauncherI18nEntry {
    const char* english;
    const char* localized;
};

#include "launcher_i18n_table.inc"

static void note_missing(const char* english) {
    static int dump = -1;
    if (dump < 0) {
        const char* v = std::getenv("TSR_I18N_DUMP");
        dump = v && v[0] == '1';
    }
    if (!dump || !english || !english[0]) return;
    static std::set<std::string> seen;
    if (!seen.insert(english).second) return;
    if (FILE* f = std::fopen("launcher_i18n_missing.txt", "a")) {
        std::fprintf(f, "%s\n", english);
        std::fclose(f);
    }
}

const char* launcher_i18n_language(void) {
    const char* language = psx_launcher_language();
    return language && language[0] ? language : "en";
}

const char* launcher_i18n_text(const char* english) {
    if (!english) return "";
    const char* language = launcher_i18n_language();
    if (std::strncmp(language, "en", 2) == 0) return english;
    for (const auto& l : k_languages) {
        if (std::strncmp(language, l.code, 2) != 0) continue;
        for (int i = 0; i < l.count; ++i)
            if (std::strcmp(l.entries[i].english, english) == 0) return l.entries[i].localized;
        note_missing(english);
        return english;
    }
    return english;
}

int launcher_i18n_language_option(char* package_id, char* feature_id,
                                  char* option_id, int capacity) {
    return psx_launcher_language_option(package_id, feature_id, option_id, capacity);
}
