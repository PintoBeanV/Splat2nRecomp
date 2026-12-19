/* SPDX-License-Identifier: GPL-3.0-or-later
 * Splat2nRecomp 2026-11-28: the shader helper (libs/ryu_shader_helper, Ryujinx's MIT shader translator in a child process,
 * built by tools/33_build_shader_helper.ps1 into <exe folder>\shader_helper\). Game-agnostic. Included by nvn_vk.c.
 * mx_translate turns any stage with jumps into one for(;;) switch dispatcher that the GPU compiler cannot optimise;
 * Ryujinx's translator emits structured control flow (tutorial: GPU 35 -> 10 ms per frame, PERFORMANCE.md). Used for
 * vertex / fragment stages whose mx_translate text has the dispatcher and no screen-scale fixups; anything the helper
 * cannot do keeps mx_translate's text. SPLAT_RYU=0 turns it off (the stage hash changes with it: separate records). */
static SRWLOCK g_ryu_lock = SRWLOCK_INIT;
static int g_ryu_state = -1;                     /* -1 not tried, 0 off / dead, 1 running */
static HANDLE g_ryu_in, g_ryu_out, g_ryu_proc;
static volatile LONG64 g_ryu_ok, g_ryu_fail;
static char g_ryu_exe[MAX_PATH];
static int ryu_wanted(void) {                    /* any thread: on when the helper is there and SPLAT_RYU is not 0 */
    static int w = -1;
    if (w < 0) {
        const char *e = getenv("SPLAT_RYU");
        char exe[MAX_PATH]; DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH); char *sl = n ? strrchr(exe, '\\') : NULL;
        if (sl) { *sl = 0; snprintf(g_ryu_exe, sizeof g_ryu_exe, "%s\\shader_helper\\splat_shader_helper.exe", exe); }
        w = (!e || atoi(e) != 0) && g_ryu_exe[0] && GetFileAttributesA(g_ryu_exe) != INVALID_FILE_ATTRIBUTES;
        printf("nvn_vk_ryu: shader helper %s\n", w ? g_ryu_exe : e && !atoi(e) ? "off (SPLAT_RYU=0)" : "not found (tools/33_build_shader_helper.ps1): every stage from mx_translate");
        fflush(stdout);
    }
    return w;
}
static int ryu_start(void) {                     /* g_ryu_lock held */
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE in_r, in_w, out_r, out_w;
    if (!CreatePipe(&in_r, &in_w, &sa, 1 << 20)) return 0;
    if (!CreatePipe(&out_r, &out_w, &sa, 1 << 20)) { CloseHandle(in_r); CloseHandle(in_w); return 0; }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0); SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si = {sizeof si}; PROCESS_INFORMATION pi;
    si.dwFlags = STARTF_USESTDHANDLES; si.hStdInput = in_r; si.hStdOutput = out_w; si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    char cmd[MAX_PATH + 4]; snprintf(cmd, sizeof cmd, "\"%s\"", g_ryu_exe);
    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(in_r); CloseHandle(out_w);
    if (!ok) { CloseHandle(in_w); CloseHandle(out_r); return 0; }
    {   /* the helper ends with the game (a job object closes it if the game is killed) */
        HANDLE job = CreateJobObjectA(NULL, NULL);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li; memset(&li, 0, sizeof li);
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (job && SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li)) AssignProcessToJobObject(job, pi.hProcess);
    }
    CloseHandle(pi.hThread);
    g_ryu_proc = pi.hProcess; g_ryu_in = in_w; g_ryu_out = out_r;
    return 1;
}
static int ryu_io(HANDLE h, void *p, DWORD n, int wr) {
    for (DWORD done = 0, k; done < n; done += k)
        if (!(wr ? WriteFile(h, (char *)p + done, n - done, &k, NULL) : ReadFile(h, (char *)p + done, n - done, &k, NULL)) || !k) return 0;
    return 1;
}
/* any thread: GLSL for our layout (malloc'd) or NULL (helper off, failed or dead: the caller keeps mx_translate's text) */
static char *ryu_translate(int stage, const uint8_t *code, int len, int depth_fix, const char *what) {
    if (!ryu_wanted() || (stage != 0 && stage != 1)) return NULL;
    char *res = NULL;
    AcquireSRWLockExclusive(&g_ryu_lock);
    if (g_ryu_state < 0) { g_ryu_state = ryu_start(); if (!g_ryu_state) { printf("nvn_vk_ryu: the shader helper did not start (%lu)\n", GetLastError()); fflush(stdout); } }
    if (g_ryu_state == 1) {
        uint32_t hdr[4] = {0x51525053u, (uint32_t)stage, depth_fix ? 1u : 0u, (uint32_t)len}, st[2];
        if (ryu_io(g_ryu_in, hdr, sizeof hdr, 1) && ryu_io(g_ryu_in, (void *)code, (DWORD)len, 1) && ryu_io(g_ryu_out, st, sizeof st, 0)) {
            char *t = malloc((size_t)st[1] + 1);
            if (t && ryu_io(g_ryu_out, t, st[1], 0)) {
                t[st[1]] = 0;
                if (st[0] == 0) { res = t; t = NULL; InterlockedIncrement64(&g_ryu_ok); }
                else { InterlockedIncrement64(&g_ryu_fail); printf("nvn_vk_ryu: %s kept from mx_translate: %.200s\n", what, t); fflush(stdout); }
            } else g_ryu_state = 0;
            free(t);
        } else g_ryu_state = 0;
        if (!g_ryu_state) { printf("nvn_vk_ryu: the shader helper stopped answering: mx_translate from now on\n"); fflush(stdout); }
    }
    ReleaseSRWLockExclusive(&g_ryu_lock);
    return res;
}
/* E035 fix (2026-11-29): the helper translates without the vertex attribute types, so it declares every input
 * "layout (location = n) in vec4 in_attrn;". Attributes we fetch as integers then reached the code as undefined values
 * (Vulkan: a float input fed from an integer format):
 *   - A2B10G10R10 SNORM (NVN 0x69, packed normals; fetched as R32_UINT where the GPU has no such vertex format,
 *     int_attrs bit 16 + n): Splatoon 2's map normals. The wall-ink lookups use them: ink never showed on walls;
 *   - integer formats (int_attrs bit n, signed: sint_attrs): e.g. bone indices.
 * Here the input is declared with its real type and in_attrn becomes a global the new main() fills before ryu_main():
 * SNORM decoded as Maxwell does (the same expression as mx_translate), integers as their bits (the Maxwell register). */
static char *ryu_fix_attrs(char *t, uint32_t ints, uint32_t sints) {
    if (!t || !ints) return t;
    size_t cap = strlen(t) + 8192; char *o = malloc(cap), init[4096]; int ni = 0;
    if (!o) return t;
    strcpy(o, t); init[0] = 0;
    for (unsigned n = 0; n < 16; n++) {
        int sn = (ints >> (16 + n)) & 1, in = (ints >> n) & 1;
        if (!sn && !in) continue;
        char decl[64], rep[160]; snprintf(decl, sizeof decl, "layout (location = %u) in vec4 in_attr%u;", n, n);
        char *at = strstr(o, decl);
        if (!at) continue;                                  /* not read by this stage */
        if (sn) snprintf(rep, sizeof rep, "layout (location = %u) in uint mx_raw_attr%u;\nvec4 in_attr%u;", n, n, n);
        else snprintf(rep, sizeof rep, "layout (location = %u) in %s mx_raw_attr%u;\nvec4 in_attr%u;", n, (sints >> n) & 1 ? "ivec4" : "uvec4", n, n);
        size_t dl = strlen(decl), rl = strlen(rep);
        memmove(at + rl, at + dl, strlen(at + dl) + 1); memcpy(at, rep, rl);
        if (sn) ni += snprintf(init + ni, sizeof init - ni,
            " in_attr%u = vec4(max(float(int(mx_raw_attr%u << 22u) >> 22) / 511.0, -1.0), max(float(int(mx_raw_attr%u << 12u) >> 22) / 511.0, -1.0),"
            " max(float(int(mx_raw_attr%u << 2u) >> 22) / 511.0, -1.0), max(float(int(mx_raw_attr%u) >> 30), -1.0));", n, n, n, n, n);
        else ni += snprintf(init + ni, sizeof init - ni, " in_attr%u = %s(mx_raw_attr%u);", n, (sints >> n) & 1 ? "intBitsToFloat" : "uintBitsToFloat", n);
        if (ni >= (int)sizeof init - 400) break;
    }
    if (!ni) { free(o); return t; }
    /* the calls of ryu_main() in our main(), else main() renamed and a new one */
    char *call = NULL, *q = o; while ((q = strstr(q, "ryu_main();"))) { call = q; q += 11; }
    if (call) {
        size_t il = strlen(init);
        memmove(call + il, call, strlen(call) + 1); memcpy(call, init, il);
    } else {
        char *m = NULL; q = o; while ((q = strstr(q, "void main()"))) { m = q; q += 11; }
        if (!m) { free(o); return t; }
        memmove(m + 13, m + 9, strlen(m + 9) + 1); memcpy(m, "void ryu_main", 13);      /* "void main" -> "void ryu_main" */
        size_t L = strlen(o); snprintf(o + L, cap - L, "\nvoid main() {%s ryu_main(); }\n", init);
    }
    static volatile LONG nlog;
    if (InterlockedIncrement(&nlog) <= 3) { printf("nvn_vk_ryu: integer / packed vertex inputs typed in the helper's text (attrs 0x%x)\n", ints); fflush(stdout); }
    free(t);
    return o;
}
/* the dispatcher loop and none of the screen-scale fixups (Ryujinx's render scale is fixed at 1 in the helper) */
static int ryu_wants_text(const char *glsl) { return strstr(glsl, "for (;;)") && !strstr(glsl, "mx_fcs") && !strstr(glsl, "mx_tf("); }
