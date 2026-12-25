#ifndef TSR_LAUNCHER_HOST_H
#define TSR_LAUNCHER_HOST_H

/* Toy Story Racer - started from another launcher (RecompLauncher and the
 * ones that read recomplauncher.json). Included by codegen_setup.c only.
 *
 *   --prepare --game=<disc> [--pal60]   the setup without a window: generates
 *       and builds that disc's version, and builds again, from their own
 *       extracted discs, the versions an older release built. Prints
 *       "progress <0..1> <text>"; 0 when done.
 *   RECOMPLAUNCHER=1   the setup executable stays until the game it started
 *       (and any version the game switched to) has closed, so the launcher
 *       sees the play time and backs up the saves after it.
 *   RECOMPLAUNCHER_DATA/options.toml   the settings the launcher shows: the
 *       ones changed there go into the version's own files before the start,
 *       the ones changed in the game come back at the end.
 *
 * Without these arguments and variables nothing here runs. */

#if defined(_WIN32)

#define LH_STAMP ".tsr_built"      /* in build-release/: the release it was built from */
#define LH_TEXT 65536

static int lh_on(void) {
    const char* e = getenv("RECOMPLAUNCHER");
    return e && e[0] == '1';
}

/* ---- text files with [section] key = value ------------------------------------ */

/* The value line of key in the block [from, to): its start and end, or NULL. */
static char* lh_line(char* from, const char* to, const char* key, char** end) {
    const size_t n = strlen(key);
    for (char* p = from; p && p < to;) {
        char* e = strchr(p, '\n');
        if (!e) e = p + strlen(p);
        if (!strncmp(p, key, n) && (p[n] == ' ' || p[n] == '=')) { *end = e; return p; }
        p = *e ? e + 1 : NULL;
    }
    return NULL;
}

/* The block of a section "[name]", or of a mod option's feature: from the
 * line after its header to the next header. NULL when the file has none. */
static char* lh_block(char* text, const char* section, const char* feature, char** end) {
    char head[160];
    char* p;
    if (feature) {
        snprintf(head, sizeof head, "package_id = \"toystoryracer.widescreen\"\nid = \"%s\"", feature);
        char* f = strstr(text, head);
        char* next = f ? strstr(f, "\n[[") : NULL;
        p = f ? strstr(f, "[feature.values]\n") : NULL;
        if (!p || (next && p > next)) return NULL;
        p += strlen("[feature.values]\n");
    } else {
        const size_t n = strlen(section);
        for (p = text; p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
            if (*p == '[' && !strncmp(p + 1, section, n) && p[1 + n] == ']') break;
        if (!p) return NULL;
        p = strchr(p, '\n') ? strchr(p, '\n') + 1 : p + strlen(p);
    }
    char* q = *p == '[' ? p : strstr(p, "\n[");
    *end = q ? q + (*q == '\n') : p + strlen(p);
    return p;
}

static int lh_get(char* text, const char* section, const char* feature, const char* key, char* out, size_t cap) {
    char *end, *e, *b = lh_block(text, section, feature, &end);
    char* l = b ? lh_line(b, end, key, &e) : NULL;
    char* v = l ? strchr(l, '=') : NULL;
    if (!v || v > e) return 0;
    for (++v; *v == ' '; ++v) {}
    while (e > v && (e[-1] == ' ' || e[-1] == '\r')) --e;
    snprintf(out, cap, "%.*s", (int)(e - v), v);
    return out[0] != 0;
}

/* text (LH_TEXT bytes): what lies in [at, end) becomes with */
static int lh_put(char* text, char* at, const char* end, const char* with) {
    const size_t tail = strlen(end) + 1u, n = strlen(with);
    if ((size_t)(at - text) + n + tail > LH_TEXT) return 0;
    memmove(at + n, end, tail);
    memcpy(at, with, n);
    return 1;
}

static int lh_set(char* text, const char* section, const char* feature, const char* key, const char* value) {
    char line[TSS_PATH_CAP + 256];
    char *end, *e, *b = lh_block(text, section, feature, &end);
    if (b) {
        char* l = lh_line(b, end, key, &e);
        snprintf(line, sizeof line, "%s = %s%s", key, value, l ? "" : "\n");
        return lh_put(text, l ? l : b, l ? e : b, line);
    }
    char* at = text + strlen(text);
    if (feature) {
        /* a feature at its defaults has no values, or no entry at all */
        snprintf(line, sizeof line, "package_id = \"toystoryracer.widescreen\"\nid = \"%s\"", feature);
        char* f = strstr(text, line);
        if (f) {
            char* next = strstr(f, "\n[[");
            at = next ? next + 1 : at;
            snprintf(line, sizeof line, "%s[feature.values]\n%s = %s\n%s", at > text && at[-1] != '\n' ? "\n" : "",
                     key, value, next ? "\n" : "");
        } else {
            snprintf(line, sizeof line, "%s\n[[feature]]\npackage_id = \"toystoryracer.widescreen\"\nid = \"%s\"\n"
                     "enabled = true\n[feature.values]\n%s = %s\n",
                     strstr(text, "id = \"toystoryracer.widescreen\"") ? "" : "\n[[package]]\nid = \"toystoryracer.widescreen\"\n",
                     feature, key, value);
        }
        if (!text[0]) { snprintf(text, LH_TEXT, "format_version = 2\n"); at = text + strlen(text); }
    } else {
        snprintf(line, sizeof line, "%s[%s]\n%s = %s\n", text[0] ? "\n" : "", section, key, value);
    }
    return lh_put(text, at, at, line);
}

static char* lh_load(const char* path) {
    char* text = (char*)calloc(1, LH_TEXT);
    long n = 0;
    char* file = text ? tss_read(path, &n) : NULL;
    if (file && n < LH_TEXT - 4096) {
        size_t o = 0;
        for (long i = 0; i < n; ++i) if (file[i] != '\r') text[o++] = file[i];
    } else if (file) { free(text); text = NULL; }   /* not one of ours */
    free(file);
    return text;
}

/* ---- the settings the launcher shows ------------------------------------------- */

/* options.toml's flat keys and where the game keeps them */
static const struct { const char *key, *section, *feature, *own, *normal; } LH_OPTIONS[] = {
    { "screen",       "video",      NULL,          "fullscreen",          "2" },
    { "resolution",   "video",      NULL,          "internal_resolution", "\"display\"" },
    { "antialiasing", "video",      NULL,          "antialiasing",        "0" },
    { "player1",      "controller", NULL,          "p1_device",           "\"keyboard\"" },
    { "language",     NULL,         "quick-start", "language",            "\"ask\"" },
    { "aspect",       NULL,         "widescreen",  "aspect",              "\"fit\"" },
    { "hud_size",     NULL,         "widescreen",  "hud_size",            "\"85\"" },
    { "button_icons", NULL,         "widescreen",  "button_icons",        "\"auto\"" },
};
#define LH_NOPTIONS (int)(sizeof LH_OPTIONS / sizeof LH_OPTIONS[0])

static int lh_flat_get(char* text, const char* key, char* out, size_t cap) {
    char *e, *l = lh_line(text, text + strlen(text), key, &e);
    char* v = l ? strchr(l, '=') : NULL;
    if (!v || v > e) return 0;
    for (++v; *v == ' '; ++v) {}
    snprintf(out, cap, "%.*s", (int)(e - v), v);
    return out[0] != 0;
}

/* Before the start (back 0): the launcher's changes into version v's files.
 * After it (back 1): v's values into options.toml, and into its copy, which
 * tells the launcher's next changes from the game's. */
static void lh_options(int v, int back) {
    const char* data = getenv("RECOMPLAUNCHER_DATA");
    char root[PATH_CAP], path[4][PATH_CAP + 48];
    version_root(v, root);
    snprintf(path[0], sizeof path[0], "%s/build-release/settings.toml", root);
    snprintf(path[1], sizeof path[1], "%s/build-release/mods/state.toml", root);
    snprintf(path[2], sizeof path[2], "%s/options.toml", data ? data : "");
    snprintf(path[3], sizeof path[3], "%s/options.last", data ? data : "");
    char* t[4];
    int changed[2] = { 0, 0 };
    for (int i = 0; i < 4; ++i) t[i] = i < 2 || data ? lh_load(path[i]) : (char*)calloc(1, LH_TEXT);
    if (t[0] && t[1] && t[2] && t[3]) {
        char want[256], last[256], have[256], saves[PATH_CAP + 16], quoted[PATH_CAP + 32];
        if (!back) {
            /* no launcher window has chosen a controller: the one plugged in */
            const char* pad = getenv("RECOMPLAUNCHER_PAD");
            if (pad && pad[0] && !lh_get(t[0], "controller", NULL, "p1_device", have, sizeof have))
                changed[0] |= lh_set(t[0], "controller", NULL, "p1_device", "\"auto\"");
            /* every version on one memory card; a folder the launcher moved
             * leaves the old paths behind */
            int gone = !lh_get(t[0], "memcard", NULL, "dir", have, sizeof have);
            if (!gone) {
                snprintf(saves, sizeof saves, "%.*s", (int)strlen(have) - 2, have + 1);
                gone = strchr(saves, ':') && !is_dir(saves);
            }
            if (gone) {
                snprintf(saves, sizeof saves, "%s/saves", s_root);
                _mkdir(saves);
                snprintf(quoted, sizeof quoted, "\"%s\"", saves);
                changed[0] |= lh_set(t[0], "memcard", NULL, "dir", quoted);
                snprintf(quoted, sizeof quoted, "\"%s/card1.mcd\"", saves);
                lh_set(t[0], "memcard", NULL, "card1", quoted);
                snprintf(quoted, sizeof quoted, "\"%s/card2.mcd\"", saves);
                lh_set(t[0], "memcard", NULL, "card2", quoted);
            }
        }
        for (int i = 0; i < LH_NOPTIONS; ++i) {
            const char *sec = LH_OPTIONS[i].section, *fea = LH_OPTIONS[i].feature, *own = LH_OPTIONS[i].own;
            char* mine = t[fea ? 1 : 0];
            if (!lh_get(mine, sec, fea, own, have, sizeof have)) snprintf(have, sizeof have, "%s", LH_OPTIONS[i].normal);
            if (back) {
                for (int k = 2; k < 4; ++k) {
                    char line[320];
                    char *e, *l = lh_line(t[k], t[k] + strlen(t[k]), LH_OPTIONS[i].key, &e);
                    snprintf(line, sizeof line, "%s = %s%s", LH_OPTIONS[i].key, have, l ? "" : "\n");
                    char* at = l ? l : t[k] + strlen(t[k]);
                    lh_put(t[k], at, l ? e : at, line);
                }
                continue;
            }
            if (!lh_flat_get(t[2], LH_OPTIONS[i].key, want, sizeof want)) continue;
            if (lh_flat_get(t[3], LH_OPTIONS[i].key, last, sizeof last) && !strcmp(want, last)) continue;
            if (!strcmp(want, have)) continue;
            if (lh_set(mine, sec, fea, own, want)) changed[fea ? 1 : 0] = 1;
        }
        if (changed[1]) {
            char mods[PATH_CAP + 32];
            snprintf(mods, sizeof mods, "%s/build-release/mods", root);
            _mkdir(mods);
        }
        for (int i = 0; i < 2; ++i) if (changed[i]) tss_write(path[i], t[i]);
        if (back && data) for (int k = 2; k < 4; ++k) tss_write(path[k], t[k]);
    }
    for (int i = 0; i < 4; ++i) free(t[i]);
}

/* ---- Play ------------------------------------------------------------------------ */

/* version v's built game, 0 when it is not built */
static int lh_exe(int v, char* out, size_t cap) {
    char root[PATH_CAP], file[PATH_CAP + 64], name[128];
    version_root(v, root);
    snprintf(name, sizeof name, "%s", kVersions[v].cfg.exe_basename);
    snprintf(file, sizeof file, "%s/build-release/psxrecomp_exe_name-psx-runtime.txt", root);
    char* published = read_text(file);
    if (published) {
        published[strcspn(published, "\r\n")] = '\0';
        if (published[0]) snprintf(name, sizeof name, "%s", published);
        free(published);
    }
    snprintf(out, cap, "%s/build-release/%s.exe", root, name);
    snprintf(file, sizeof file, "%s/%s", root, kVersions[v].cfg.gen_marker_relpath);
    return is_file(out) && is_file(file);
}

/* Portable build tools the setup downloads stay in the launcher's folder
 * (a copy another recompiled game already has on this PC is used as it is). */
static void lh_own_cache(void) {
    const char* data = getenv("RECOMPLAUNCHER_DATA");
    char dir[PATH_CAP + 64];
    if (!data || !data[0]) return;
    snprintf(dir, sizeof dir, "%s/cache/retcomm/cmake-clang-v1", data);
    if (!getenv("RETCOMM_TOOLCHAIN_CACHE")) _putenv_s("RETCOMM_TOOLCHAIN_CACHE", dir);
    snprintf(dir, sizeof dir, "%s/cache/ccache", data);
    if (!getenv("CCACHE_DIR")) _putenv_s("CCACHE_DIR", dir);
}

/* The game of version v, until it and everything it started have closed. */
static void lh_play(int v, int argc, char** argv) {
    char exe[PATH_CAP + 160], root[PATH_CAP], cmd[8192];
    if (!lh_exe(v, exe, sizeof exe)) return;
    version_root(v, root);
    use_version(v);
    lh_options(v, 0);
    size_t n = (size_t)snprintf(cmd, sizeof cmd, "\"%s\"", exe);
    for (int i = 1; i < argc && n < sizeof cmd - 4; ++i)
        n += (size_t)snprintf(cmd + n, sizeof cmd - n, " \"%s\"", argv[i]);
    if (n >= sizeof cmd - 4) return;

    HANDLE job = CreateJobObjectA(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit;
    memset(&limit, 0, sizeof limit);
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;   /* the launcher's Stop */
    if (job) SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof limit);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, root, &si, &pi)) return;
    const int in_job = job && AssignProcessToJobObject(job, pi.hProcess);
    AllowSetForegroundWindow(pi.dwProcessId);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    while (in_job) {   /* another version, or the disc setup, opened from the game */
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION acc;
        if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &acc, sizeof acc, NULL) ||
            !acc.ActiveProcesses) break;
        Sleep(300);
    }
    const int last = read_choice();
    lh_options(last >= 0 && lh_exe(last, exe, sizeof exe) ? last : v, 1);
    ExitProcess(code);
}

/* ---- --prepare --------------------------------------------------------------------- */

static float s_lh_from, s_lh_to, s_lh_at;

static void lh_say(float at, const char* text) {
    if (at > s_lh_at) s_lh_at = at;
    printf("progress %.3f %s\n", s_lh_at, text);
    fflush(stdout);
}

static void lh_progress(void* ctx, float at, const char* text) {
    static char was[256];
    static int per_mille = -1;
    (void)ctx;
    if (!text) text = was;
    const float whole = at >= 0.0f ? s_lh_from + (s_lh_to - s_lh_from) * (at > 1.0f ? 1.0f : at) : s_lh_at;
    if (at < 0.0f && strncmp(text, "Building ", 9) != 0) { printf("%s\n", text); fflush(stdout); return; }   /* the log */
    if ((int)(whole * 1000.0f) == per_mille && !strcmp(was, text)) return;
    per_mille = (int)(whole * 1000.0f);
    if (text != was) snprintf(was, sizeof was, "%s", text);
    lh_say(whole, text);
}

static void lh_release(char* out, size_t cap) {
    char path[PATH_CAP + 16];
    snprintf(path, sizeof path, "%s/VERSION", s_root);
    char* text = read_text(path);
    snprintf(out, cap, "%s", text ? text : "?");
    out[strcspn(out, "\r\n")] = '\0';
    free(text);
}

static int lh_current(int v) {
    char exe[PATH_CAP + 160], path[PATH_CAP + 64], root[PATH_CAP], now[64];
    if (!lh_exe(v, exe, sizeof exe)) return 0;
    version_root(v, root);
    snprintf(path, sizeof path, "%s/build-release/" LH_STAMP, root);
    char* built = read_text(path);
    lh_release(now, sizeof now);
    const int same = built && !strcmp(built, now);
    free(built);
    return same;
}

/* A disc version v can be generated from: the player's when it is that
 * one's, its extracted files, or the image it was made from. */
static int lh_disc(int v, const char* given, int given_v, char* out, size_t cap) {
    char root[PATH_CAP], path[PATH_CAP + 64];
    version_root(v, root);
    snprintf(out, cap, "%s/tsr_data/disc.psxdisc", root);
    if (is_file(out)) return 1;
    if (given && given_v >= 0 && !strcmp(kVersions[given_v].serial, kVersions[v].serial)) {
        snprintf(out, cap, "%s", given);
        return 1;
    }
    for (int o = 0; o < NVERSIONS; ++o) {     /* its twin of the other standard */
        if (o == v || strcmp(kVersions[o].serial, kVersions[v].serial)) continue;
        version_root(o, path);
        snprintf(out, cap, "%s/tsr_data/disc.psxdisc", path);
        if (is_file(out)) return 1;
    }
    snprintf(path, sizeof path, "%s/build-release/disc.cfg", root);
    char* cfg = read_text(path);
    if (!cfg) return 0;
    cfg[strcspn(cfg, "\r\n")] = '\0';
    snprintf(out, cap, "%s", cfg);
    free(cfg);
    return out[0] && is_file(out);
}

static int lh_build(int v, const char* disc, char* err, size_t err_cap) {
    static RecompLauncherCGameInfo gi;
    char root[PATH_CAP], stamp[PATH_CAP + 64], out[PATH_CAP], now[64];
    version_root(v, root);
    snprintf(stamp, sizeof stamp, "%s/build-release/" LH_STAMP, root);
    remove(stamp);                      /* back only once the build is whole */
    if (!link_framework(v)) {
        snprintf(err, err_cap, "Could not link the framework into %s.", root);
        return 0;
    }
    use_version(v);
    memset(&gi, 0, sizeof gi);
    psxrecomp_codegen_host_apply(&gi, &kVersions[v].cfg);
    if (!gi.prepare_with_progress) {
        snprintf(err, err_cap, "The setup's files are not complete: install the release again.");
        return 0;
    }
    const float from = s_lh_from, to = s_lh_to;
    s_lh_to = from + (to - from) * 0.35f;
    int ok = gi.prepare_with_progress(disc, out, sizeof out, err, err_cap, lh_progress, NULL);
    s_lh_from = s_lh_to;
    s_lh_to = to;
    ok = ok && psxrecomp_codegen_host_rebuild_now(err, err_cap, lh_progress, NULL);
    s_lh_from = to;
    if (!ok) return 0;
    lh_release(now, sizeof now);
    return tss_write(stamp, now);
}

static int lh_prepare(int argc, char** argv) {
    const char* disc = NULL;
    char source[PATH_CAP + 64], err[1024] = "", exe[PATH_CAP + 160];
    int pal60 = 0, target = -1, todo[NVERSIONS], n = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strncmp(argv[i], "--game=", 7)) disc = argv[i] + 7;
        else if (!strcmp(argv[i], "--game") && i + 1 < argc) disc = argv[++i];
        else if (!strcmp(argv[i], "--pal60")) pal60 = 1;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!s_root[0]) { printf("This program is not in its release's folder: install the release again.\n"); return 1; }
    lh_own_cache();
    _putenv_s(kVersions[0].cfg.force_setup_env, "");
    if (disc && disc[0]) {
        if (!is_file(disc)) { printf("wrong-input game The file is not there: %s\n", disc); return 2; }
        /* the disc first, then its standard: the American one has only its own */
        _putenv_s("TSR_SETUP_PAL60", "0");
        target = disc_version(disc);
        if (target < 0) {
            printf("wrong-input game This is not one of the three discs the game knows: Europe (Es, It, Nl), USA or "
                   "Europe (Fr, De), as a .cue with its .bin, or the .bin.\n");
            return 2;
        }
        if (pal60 && !strncmp(kVersions[target].serial, "SLES", 4)) {
            _putenv_s("TSR_SETUP_PAL60", "1");
            target = disc_version(disc);
            if (target < 0) { printf("The PAL 60 Hz files are missing: install the release again.\n"); return 1; }
        }
        if (!lh_current(target)) todo[n++] = target;
    }
    /* what an older release built, too: a switch of version must not start it */
    int built = 0;
    for (int v = 0; v < NVERSIONS; ++v) {
        if (v == target || !lh_exe(v, exe, sizeof exe)) continue;
        ++built;
        if (!lh_current(v)) todo[n++] = v;
    }
    if (target < 0 && !built) { printf("Choose your copy of the game first.\n"); return 1; }
    const int before = read_choice();
    for (int i = 0; i < n; ++i) {
        const int v = todo[i], fresh = !lh_exe(v, exe, sizeof exe);
        s_lh_from = (float)i / (float)n;
        s_lh_to = (float)(i + 1) / (float)n;
        if (!lh_disc(v, disc, target, source, sizeof source)) {
            printf("Your copy of the disc %s is needed to build the game again.\n", kVersions[v].serial);
            return 1;
        }
        if (!lh_build(v, source, err, sizeof err)) { printf("%s\n", err[0] ? err : "The build failed."); return 1; }
        if (v == target && fresh) {     /* starts with the settings of the version played before */
            s_prev = before;
            s_self = v;
            adopt_settings();
        }
    }
    if (target >= 0) write_choice(target);
    const char* data = getenv("RECOMPLAUNCHER_DATA");
    if (data && data[0]) {              /* recomplauncher.json: prepare.done */
        lh_release(err, sizeof err);
        snprintf(source, sizeof source, "%s/ready.txt", data);
        if (!tss_write(source, err)) { printf("Could not write %s\n", source); return 1; }
    }
    if (n) lh_say(1.0f, "Ready to play");
    else printf("progress 1 Already built\n");
    return 0;
}

/* The first thing the setup executable does. */
static void lh_main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--prepare")) {
            const int code = lh_prepare(argc, argv);
            fflush(stdout);
            ExitProcess((UINT)code);
        }
    if (!lh_on() || !s_root[0]) return;
    lh_own_cache();
    const char* force = getenv(kVersions[0].cfg.force_setup_env);
    if (force && force[0] && force[0] != '0') return;
    const int choice = read_choice();
    if (choice >= 0) lh_play(choice, argc, argv);
    for (int v = 0; v < NVERSIONS; ++v) lh_play(v, argc, argv);
}

#endif /* _WIN32 */
#endif /* TSR_LAUNCHER_HOST_H */
