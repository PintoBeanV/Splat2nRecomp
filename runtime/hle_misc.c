/* SPDX-License-Identifier: GPL-3.0-or-later
 * Smaller SDK services (game-agnostic): nn::crypto (real, on Windows BCrypt), nn::account (one local user, offline),
 * nn::aoc (add-on content present when RtConfig.dlc_romfs exists), nn::settings language codes, nn::hid initialisers
 * (no-ops; input state comes with the SDL3 input layer), small nn::os / nn::err leftovers.
 * Layouts: Uid = 16 bytes, Nickname = char[33], UserHandle = 3 x u64 (we use the first word), LanguageCode = char[8]. */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <bcrypt.h>
#include "hostrt.h"

#define A0 (c->x[0])
#define A1 (c->x[1])
#define A2 (c->x[2])
#define A3 (c->x[3])
#define A4 (c->x[4])
#define A5 (c->x[5])
#define A6 (c->x[6])
#define A7 (c->x[7])
#define RET(v) (c->x[0] = (uint64_t)(v))
#define P(i) ((void *)(uintptr_t)c->x[i])

static void ret0(Ctx *c) { RET(0); }
static void nop(Ctx *c) { (void)c; }
/* E030 (2026-11-28): the nn::hid vibration classes (VibrationNode and subclasses) are polymorphic; their constructors write a
 * vtable. With no-op constructors the object kept whatever was in its memory, and a game that destroys one virtually
 * (Splatoon 2's Lp::Sys vibration pool: o->vtbl[0](o) on every connection) called into garbage: crash on the first rumble
 * (bomb explosion, sinking into ink). The constructors now write a vtable whose every entry is a no-op host function
 * (rumble itself is not played). A game subclass writes its own vtable after the base constructor, as on the console. */
static uint64_t g_vib_vtbl[32];
static void vib_ctor(Ctx *c) {
    if (!g_vib_vtbl[0]) { uint64_t f = hostfn_address("nn::hid::VibrationNode virtual (no-op)", nop); for (int i = 0; i < 32; i++) g_vib_vtbl[i] = f; }
    if (c->x[0]) wr64(c->x[0], (uint64_t)(uintptr_t)g_vib_vtbl);
}

/* ---------------------------------------------------------------- crypto */
/* game code can watch AES-CBC plaintext (a save section as it is written or read): crypto_add_observer() */
static void (*g_crypto_obs)(int enc, const void *plain, size_t n);
void crypto_add_observer(void (*fn)(int enc, const void *plain, size_t n)) { g_crypto_obs = fn; }
static size_t aes_cbc(int enc, void *dst, size_t dst_size, const void *key, size_t key_size, const void *iv, size_t iv_size, const void *src, size_t src_size) {
    BCRYPT_ALG_HANDLE alg; BCRYPT_KEY_HANDLE k; ULONG out = 0;
    uint8_t ivc[16];
    /* whole blocks only, as nn::crypto does: a 984-byte Mush .byml decrypts 976 bytes and the caller handles the tail */
    if (src_size > dst_size) src_size = dst_size;
    src_size &= ~(size_t)15;
    if (key_size != 16 || iv_size != 16 || !src_size) return 0;
    memcpy(ivc, iv, 16);
    if (enc && g_crypto_obs) g_crypto_obs(1, src, src_size);              /* before an in-place encrypt overwrites it */
    {   /* 2026-11-29 (save freeze): the provider opened once (opening it per call was a large part of each ~4 s save); BCrypt
         * algorithm handles may be shared between threads */
        static BCRYPT_ALG_HANDLE g_alg; static INIT_ONCE once = INIT_ONCE_STATIC_INIT; BOOL pend;
        if (InitOnceBeginInitialize(&once, 0, &pend, NULL) && pend) {
            BCRYPT_ALG_HANDLE a = NULL;
            if (!BCryptOpenAlgorithmProvider(&a, BCRYPT_AES_ALGORITHM, NULL, 0)) BCryptSetProperty(a, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_CBC, sizeof(BCRYPT_CHAIN_MODE_CBC), 0); else a = NULL;
            g_alg = a; InitOnceComplete(&once, 0, NULL);
        }
        if (!g_alg) return 0;
        alg = g_alg;
    }
    if (!BCryptGenerateSymmetricKey(alg, &k, NULL, 0, (PUCHAR)key, 16, 0)) {
        NTSTATUS s = enc ? BCryptEncrypt(k, (PUCHAR)src, (ULONG)src_size, NULL, ivc, 16, dst, (ULONG)dst_size, &out, 0)
                         : BCryptDecrypt(k, (PUCHAR)src, (ULONG)src_size, NULL, ivc, 16, dst, (ULONG)dst_size, &out, 0);
        if (s) out = 0;
        BCryptDestroyKey(k);
    }
    if (out && !enc && g_crypto_obs) g_crypto_obs(0, dst, out);           /* decrypted: the plaintext, for game code */
    {   /* TEST: SPLAT_CRYPTO_DUMP=1: buffers of 64 KB and more in plain form (decrypt: the result; encrypt: the input) */
        static int dump = -1; static volatile LONG seq;
        if (dump < 0) dump = getenv("SPLAT_CRYPTO_DUMP") && atoi(getenv("SPLAT_CRYPTO_DUMP"));
        if (dump && out >= 0x10000) {
            char path[MAX_PATH]; CreateDirectoryA("logs", NULL); CreateDirectoryA("logs\\crypto", NULL);
            snprintf(path, sizeof path, "logs\\crypto\\%02ld_%s_%zx.bin", InterlockedIncrement(&seq), enc ? "enc" : "dec", (size_t)out);
            FILE *f = fopen(path, "wb"); if (f) { fwrite(enc ? src : dst, 1, out, f); fclose(f); }
            { char bt[512]; rt_guest_backtrace(bt, sizeof bt); printf("crypto dump %s: dst %p src %p, guest calls %s\n", path, dst, src, bt); }
            strcat(path, ".other"); f = fopen(path, "wb");          /* the other side (decrypt: the input; encrypt: the result) + key + iv */
            if (f) { fwrite(enc ? dst : src, 1, out, f); fwrite(key, 1, 16, f); fwrite(iv, 1, 16, f); fclose(f); }
        }
    }
    return out;
}
/* (void *dst, size_t dstSize, const void *key, size_t keySize, const void *iv, size_t ivSize, const void *src, size_t srcSize) -> bytes */
/* RT_DUMP_DECRYPT=1 (diagnostic, game-agnostic): every decrypted result of 4 KB or more is written to
 * cache/decrypted/<n>_<size>.bin, so tools can read data files that are stored encrypted (the user's own copy). */
static void dump_decrypted(const void *p, size_t n) {
    static int on = -1; static volatile LONG seq;
    if (on < 0) on = getenv("RT_DUMP_DECRYPT") != NULL;
    if (!on || !p) return;
    CreateDirectoryA("cache", NULL); CreateDirectoryA("cache\\decrypted", NULL);
    { FILE *l = fopen("cache\\decrypted\\calls.txt", "a"); if (l) { const unsigned char *b = (const unsigned char *)p;
      fprintf(l, "%zu %02x%02x%02x%02x%02x%02x%02x%02x\n", n, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]); fclose(l); } }
    if (n < 4096) return;
    char path[96]; snprintf(path, sizeof path, "cache\\decrypted\\%03ld_%zu.bin", InterlockedIncrement(&seq), n);
    FILE *f = fopen(path, "wb"); if (f) { fwrite(p, 1, n, f); fclose(f); }
}
static void c_aes_dec(Ctx *c) { void *dst = P(0); size_t n = (size_t)A7; RET(aes_cbc(0, dst, A1, P(2), A3, P(4), A5, P(6), A7)); dump_decrypted(dst, n); }
static void c_aes_enc(Ctx *c) { RET(aes_cbc(1, P(0), A1, P(2), A3, P(4), A5, P(6), A7)); }
/* nn::crypto::detail::AesImpl<16> (AES-128 block primitive, used by the game's own CTR/CMAC code): the raw key is kept
 * at +0 of the guest object (the real one holds the expanded round keys, 176+ bytes, so 16 always fits). */
static void c_aesimpl_init(Ctx *c) {                     /* (this, const void *key, size_t keySize, bool isEncrypt) */
    if (A2 == 16) memcpy(P(0), P(1), 16);
    else rt_warn("crypto", "AesImpl<16>::Initialize key size %llu", (unsigned long long)A2);
}
/* 2026-12-09 (Plaza start freeze, dip report): one block per call made, used and destroyed a BCrypt key each time (the
 * game's CMAC over its data = thousands of key schedules). Now AES-NI with the expanded key kept per thread (BCrypt stays
 * as the fallback on CPUs without AES-NI). */
#include <wmmintrin.h>
#include <intrin.h>
#define AESX(k, r) __attribute__((target("aes,sse2"))) static __m128i aesx_##r(__m128i k) { __m128i t = _mm_aeskeygenassist_si128(k, r); t = _mm_shuffle_epi32(t, 0xff); k = _mm_xor_si128(k, _mm_slli_si128(k, 4)); k = _mm_xor_si128(k, _mm_slli_si128(k, 4)); k = _mm_xor_si128(k, _mm_slli_si128(k, 4)); return _mm_xor_si128(k, t); }
AESX(k, 0x01) AESX(k, 0x02) AESX(k, 0x04) AESX(k, 0x08) AESX(k, 0x10) AESX(k, 0x20) AESX(k, 0x40) AESX(k, 0x80) AESX(k, 0x1b) AESX(k, 0x36)
__attribute__((target("aes,sse2"))) static int aesni_enc(const uint8_t *key, const uint8_t *in, uint8_t *out) {
    static __declspec(thread) uint8_t last[16]; static __declspec(thread) __m128i rk[11]; static __declspec(thread) int have;
    if (!have || memcmp(last, key, 16)) {
        rk[0] = _mm_loadu_si128((const __m128i *)key);
        rk[1] = aesx_0x01(rk[0]); rk[2] = aesx_0x02(rk[1]); rk[3] = aesx_0x04(rk[2]); rk[4] = aesx_0x08(rk[3]); rk[5] = aesx_0x10(rk[4]);
        rk[6] = aesx_0x20(rk[5]); rk[7] = aesx_0x40(rk[6]); rk[8] = aesx_0x80(rk[7]); rk[9] = aesx_0x1b(rk[8]); rk[10] = aesx_0x36(rk[9]);
        memcpy(last, key, 16); have = 1;
    }
    __m128i x = _mm_xor_si128(_mm_loadu_si128((const __m128i *)in), rk[0]);
    for (int r = 1; r < 10; r++) x = _mm_aesenc_si128(x, rk[r]);
    _mm_storeu_si128((__m128i *)out, _mm_aesenclast_si128(x, rk[10]));
    return 1;
}
static int aesni_ok(void) { static int ok = -1; if (ok < 0) { int r[4]; __cpuid(r, 1); ok = (r[2] >> 25) & 1; if (getenv("SPLAT_AES_BCRYPT")) ok = 0;
        if (ok) {      /* FIPS-197 C.1: a wrong result keeps BCrypt */
            static const uint8_t k[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15}, p[16] = {0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff},
                                 want[16] = {0x69,0xc4,0xe0,0xd8,0x6a,0x7b,0x04,0x30,0xd8,0xcd,0xb7,0x80,0x70,0xb4,0xc5,0x5a};
            uint8_t o[16]; aesni_enc(k, p, o); if (memcmp(o, want, 16)) { ok = 0; rt_warn("crypto", "AES-NI self-test failed: BCrypt is used"); }
            uint8_t k2[16]; memset(k2, 0, 16); aesni_enc(k2, p, o);      /* (forget the test key) */
        } } return ok; }
static void c_aesimpl_enc(Ctx *c) {                      /* (this, void *dst, size_t dstSize, const void *src, size_t srcSize) */
    if (A2 >= 16 && A4 >= 16 && aesni_ok()) { uint8_t tmp[16]; aesni_enc((const uint8_t *)P(0), (const uint8_t *)P(3), tmp); memcpy(P(1), tmp, 16); goto dumped; }
    {
    static BCRYPT_ALG_HANDLE alg;
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL pending;
    if (InitOnceBeginInitialize(&once, 0, &pending, NULL) && pending) {
        BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, NULL, 0);
        BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0);
        InitOnceComplete(&once, 0, NULL);
    }
    BCRYPT_KEY_HANDLE k; ULONG out;
    if (!alg || A2 < 16 || A4 < 16) return;
    if (!BCryptGenerateSymmetricKey(alg, &k, NULL, 0, (PUCHAR)P(0), 16, 0)) {
        BCryptEncrypt(k, (PUCHAR)P(3), 16, NULL, NULL, 0, (PUCHAR)P(1), 16, &out, 0);
        BCryptDestroyKey(k);
    }
    }
dumped:
    {   /* TEST: SPLAT_CRYPTO_DUMP=1: every block (key, in, out) appended to logs\crypto\aesimpl.bin */
        static int dump = -1; static FILE *f; static SRWLOCK l = SRWLOCK_INIT;
        if (dump < 0) dump = getenv("SPLAT_CRYPTO_DUMP") && atoi(getenv("SPLAT_CRYPTO_DUMP"));
        if (dump) {
            AcquireSRWLockExclusive(&l);
            if (!f) { CreateDirectoryA("logs", NULL); CreateDirectoryA("logs\\crypto", NULL); f = fopen("logs\\crypto\\aesimpl.bin", "wb"); }
            if (f) { fwrite(P(0), 1, 16, f); fwrite(P(3), 1, 16, f); fwrite(P(1), 1, 16, f); fflush(f); }
            ReleaseSRWLockExclusive(&l);
        }
    }
}
static void c_random(Ctx *c) { BCryptGenRandom(NULL, P(0), (ULONG)A1, BCRYPT_USE_SYSTEM_PREFERRED_RNG); }

/* hash objects: the guest object's address keys a host hash handle */
typedef struct { uint64_t key; BCRYPT_HASH_HANDLE h; } HashSlot;
static HashSlot g_hash[64];
static SRWLOCK g_hash_lock = SRWLOCK_INIT;
static HashSlot *hslot(uint64_t key, int create) {
    HashSlot *r = NULL;
    AcquireSRWLockExclusive(&g_hash_lock);
    for (int i = 0; i < 64 && !r; i++) if (g_hash[i].key == key) r = &g_hash[i];
    for (int i = 0; i < 64 && !r && create; i++) if (!g_hash[i].key) { g_hash[i].key = key; r = &g_hash[i]; }
    ReleaseSRWLockExclusive(&g_hash_lock);
    return r;
}
/* 2026-11-29 (save freeze): one provider per algorithm for the run (it was opened, and left open, at every hash init) */
static BCRYPT_ALG_HANDLE alg_cached(LPCWSTR name) {
    static SRWLOCK lk = SRWLOCK_INIT; static struct { LPCWSTR name; BCRYPT_ALG_HANDLE h; } tab[8]; static int n;
    BCRYPT_ALG_HANDLE h = NULL;
    AcquireSRWLockExclusive(&lk);
    for (int i = 0; i < n; i++) if (tab[i].name == name) h = tab[i].h;
    if (!h && n < 8 && !BCryptOpenAlgorithmProvider(&h, name, NULL, 0)) { tab[n].name = name; tab[n++].h = h; }
    ReleaseSRWLockExclusive(&lk);
    return h;
}
static void hash_init(Ctx *c, LPCWSTR alg_name) {
    HashSlot *s = hslot(A0, 1);
    if (!s) { rt_warn("crypto", "too many live hash objects"); return; }
    if (s->h) { BCryptDestroyHash(s->h); s->h = NULL; }
    BCRYPT_ALG_HANDLE alg = alg_cached(alg_name);
    if (alg) BCryptCreateHash(alg, &s->h, NULL, 0, NULL, 0, 0);
}
static void h_sha256_init(Ctx *c) { hash_init(c, BCRYPT_SHA256_ALGORITHM); }
static void h_sha1_init(Ctx *c) { hash_init(c, BCRYPT_SHA1_ALGORITHM); }
static void h_md5_init(Ctx *c) { hash_init(c, BCRYPT_MD5_ALGORITHM); }
static void h_update(Ctx *c) { HashSlot *s = hslot(A0, 0); if (s && s->h) BCryptHashData(s->h, P(1), (ULONG)A2, 0); }
static void h_get(Ctx *c) {                                     /* (this, void *out, size_t size) */
    HashSlot *s = hslot(A0, 0);
    if (!s || !s->h) return;
    uint8_t buf[64]; ULONG n = 0, len = sizeof n;
    BCryptGetProperty(s->h, BCRYPT_HASH_LENGTH, (PUCHAR)&n, sizeof n, &len, 0);
    if (n > sizeof buf) n = sizeof buf;
    BCryptFinishHash(s->h, buf, n, 0);
    memcpy(P(1), buf, A2 < n ? A2 : n);
    BCryptDestroyHash(s->h); s->h = NULL;
    AcquireSRWLockExclusive(&g_hash_lock); s->key = 0; ReleaseSRWLockExclusive(&g_hash_lock);
}
static void c_sha1(Ctx *c) {                                    /* GenerateSha1Hash(void *out, size_t outSize, const void *data, size_t size) */
    BCRYPT_ALG_HANDLE alg = alg_cached(BCRYPT_SHA1_ALGORITHM); uint8_t h[20];
    if (!alg) return;
    BCryptHash(alg, NULL, 0, P(2), (ULONG)A3, h, 20);
    memcpy(P(0), h, A1 < 20 ? A1 : 20);
}

/* ---------------------------------------------------------------- account: one local, offline user */
static const uint8_t g_uid[16] = {0x50, 0x43, 0x53, 0x50, 0x4c, 0x41, 0x54, 0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
#define USER_HANDLE_TAG 0x5553455248444c31ULL
static void a_open_user(Ctx *c) { memset(P(0), 0, 24); wr64(A0, USER_HANDLE_TAG); RET(0); }          /* (UserHandle *[, const Uid &]) */
static void a_get_uid(Ctx *c) { memcpy(P(0), g_uid, 16); RET(0); }                                     /* (Uid *, ...) */
static void a_nickname(Ctx *c) {                                                                       /* (Nickname *, const Uid &) */
    memset(P(0), 0, 33);
    snprintf(P(0), 33, "%s", "Player");
    RET(0);
}
static void a_list_users(Ctx *c) { if ((int)A2 > 0) memcpy(P(1), g_uid, 16); wr32(A0, (int)A2 > 0 ? 1 : 0); RET(0); }   /* (int *count, Uid *, int max) */
static void a_exists(Ctx *c) { wr8(A0, 1); RET(0); }                                                    /* (bool *, const Uid &) */
/* Network service account (a Nintendo Account linked for online play). Offline there is none; a game can ask for a
 * local stand-in (2026-12-19, Splat2's Deca Tower menus offline): "available", Ensure = success, a fixed made-up id.
 * Nothing is ever sent anywhere: the runtime has no network. */
static int g_nsa_local;
void rt_account_set_local_nsa(int on) { g_nsa_local = on; }
static void a_nsa_available(Ctx *c) { wr8(A0, g_nsa_local ? 1 : 0); RET(0); }                          /* (bool *, const UserHandle &) */
static void a_no_network(Ctx *c) { RET(0x7c7c); }                                                       /* placeholder failure Result (module 124) */
static void a_nsa_ensure(Ctx *c) { RET(g_nsa_local ? 0 : 0x7c7c); }
static void a_nsa_id(Ctx *c) { if (!g_nsa_local) { RET(0x7c7c); return; } uint64_t id = 0x5350324c4f43414cull; memcpy((void *)(uintptr_t)A0, &id, 8); RET(0); }

/* ---------------------------------------------------------------- add-on content */
static void aoc_list(Ctx *c) {                                  /* ListAddOnContent(int *out, int offset, int count) -> int */
    int n = 0;
    DWORD a = g_cfg.dlc_romfs ? GetFileAttributesA(g_cfg.dlc_romfs) : INVALID_FILE_ATTRIBUTES;
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && (int)A1 == 0 && (int)A2 > 0) {
        wr32(A0, 0x65);                                         /* Octo Expansion: title 0100F8F0000A3065 = add-on base ...A3000 + 0x65 */
        n = 1;
    }
    rt_log("fs", "ListAddOnContent -> %d", n);
    RET(n);
}

/* ---------------------------------------------------------------- settings */
static const char *g_lang[] = {"ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru", "zh-TW", "en-GB", "fr-CA", "es-419", "zh-Hans", "zh-Hant"};
static void s_lang_make(Ctx *c) {                               /* LanguageCode::Make(Language) -> LanguageCode in x0 */
    uint64_t v = 0;
    uint32_t i = (uint32_t)A0;
    if (i < sizeof g_lang / sizeof g_lang[0]) memcpy(&v, g_lang[i], strlen(g_lang[i]));
    RET(v);
}
static void s_lang_eq(Ctx *c) { RET(rd64(A0) == rd64(A1)); }

/* ---------------------------------------------------------------- nn::util::BinaryFileHeader::IsValid(int64 signature, int major, int minor, int micro)
 * Header (nnheaders util_BinaryFormat.h): +0 u64 signature, +8 version {u8 micro, u8 minor, u16 major}, +0xC u16 BOM.
 * Checked: signature, little-endian BOM (0xFEFF), same major, minor not newer than the reader. */
static void u_bfh_valid(Ctx *c) {
    uint64_t h = A0;
    uint32_t ver = rd32(h + 8);
    int major = (int)(ver >> 16), minor = (int)((ver >> 8) & 0xff);
    int ok = rd64(h) == A1 && rd16(h + 12) == 0xFEFF && major == (int)A2 && minor <= (int)A3;
    if (!ok) rt_warn("fs", "BinaryFileHeader::IsValid failed: sig %llx (want %llx) ver %d.%d (want %d.%d) bom %x",
                     (unsigned long long)rd64(h), (unsigned long long)A1, major, minor, (int)A2, (int)A3, rd16(h + 12));
    RET(ok);
}

/* ---------------------------------------------------------------- nn::util binary resources (BFRES, BNTX, ... share this)
 * Header: +0xE u8 alignShift, +0x14 u16 flag (bit 0 = relocated), +0x16 u16 firstBlock, +0x18 u32 relTable, +0x1C u32 size.
 * _RLT table (documented by the BFRES/BNTX tools): {u32 '_RLT', u32 position (of the table in the file), s32 sectionCount, u32}
 *   Section[n] (0x18): {u64 ptr, u32 position, u32 size, s32 entryIndex, s32 entryCount}
 *   Entry (8, after the sections): {u32 position, u16 structCount, u8 offsetCount, u8 paddingCount}
 * Each entry: at file + position, structCount times: offsetCount 64-bit offsets, then paddingCount 64-bit words skipped.
 * An offset becomes base + offset, where base is the file start, or (ptr - position) when the section was placed elsewhere. */
static void rlt_apply(uint64_t t, int sign) {
    uint64_t file = t - rd32(t + 4);
    int ns = (int)rd32(t + 8);
    if (rd32(t) != 0x544c525fu || ns <= 0 || ns > 64) { rt_warn("fs", "RelocationTable at %llx: bad header", (unsigned long long)t); return; }
    /* Relocate sets the file header's relocated flag (+0x14 bit 0) and Unrelocate clears it: the game only checks
     * IsRelocated, and without the flag a second load of the same file added the base twice (crash at 0x7101a880c4). */
    uint16_t flag = rd16(file + 0x14);
    if ((sign > 0) == ((flag & 1) != 0)) return;
    wr16(file + 0x14, (uint16_t)(sign > 0 ? flag | 1 : flag & ~1u));
    uint64_t ent = t + 16 + (uint64_t)ns * 0x18;
    for (int i = 0; i < ns; i++) {
        uint64_t sec = t + 16 + (uint64_t)i * 0x18, ptr = rd64(sec);
        uint64_t base = ptr ? ptr - rd32(sec + 8) : file;
        int first = (int)rd32(sec + 16), count = (int)rd32(sec + 20);
        for (int e = first; e < first + count; e++) {
            uint64_t en = ent + (uint64_t)e * 8, at = file + rd32(en);
            int structs = rd16(en + 4), offs = rd8(en + 6), pad = rd8(en + 7);
            for (int k = 0; k < structs; k++) {
                for (int o = 0; o < offs; o++, at += 8) { uint64_t v = rd64(at); if (v) wr64(at, sign > 0 ? v + base : v - base);   /* 0 = null pointer, left alone */ }
                at += (uint64_t)pad * 8;
            }
        }
    }
}
static void u_relocate(Ctx *c) { rlt_apply(A0, 1); }
static void u_unrelocate(Ctx *c) { rlt_apply(A0, -1); }
static void u_get_rlt(Ctx *c) { uint32_t o = rd32(A0 + 0x18); RET(o ? A0 + o : 0); }
static void u_is_relocated(Ctx *c) { RET(rd16(A0 + 0x14) & 1); }
static void u_set_relocated(Ctx *c) { wr16(A0 + 0x14, (uint16_t)((rd16(A0 + 0x14) & ~1u) | (A1 & 1))); }
static void u_endian_reverse(Ctx *c) { RET(rd16(A0 + 12) == 0xFFFE); }
static void u_first_block(Ctx *c) { uint16_t o = rd16(A0 + 0x16); RET(o ? A0 + o : 0); }
static void u_alignment(Ctx *c) { RET(1ULL << (rd8(A0 + 0xE) & 63)); }
static void u_align_valid(Ctx *c) { RET((A0 & ((1ULL << (rd8(A0 + 0xE) & 63)) - 1)) == 0); }
static void u_sig_valid(Ctx *c) { RET(rd64(A0) == A1); }
static void u_file_size(Ctx *c) { RET(rd32(A0 + 0x1C)); }
static void u_block_size(Ctx *c) { RET(rd32(A0 + 8)); }

static const ImportDef defs[] = {
    {"_ZN2nn6crypto6detail7AesImplILm16EE10InitializeEPKvmb", c_aesimpl_init},
    {"_ZNK2nn6crypto6detail7AesImplILm16EE12EncryptBlockEPvmPKvm", c_aesimpl_enc},
    /* offline: services that only report or talk to the network do nothing */
    {"_ZN2nn7friends29DeclareOpenOnlinePlaySessionERKNS_7account3UidE", ret0}, {"_ZN2nn7friends29DeclareCloseOnlinePlaySessionERKNS_7account3UidE", ret0},
    {"_ZN2nn7friends6FriendC1Ev", nop}, {"_ZN2nn7friends10InitializeEv", nop}, {"_ZN2nn7friends12SetAllocatorEPFPvmEPFvS1_mE", nop},
    {"_ZN2nn5prepo10PlayReportC1Ev", nop}, {"_ZN2nn5prepo10PlayReport9SetBufferEPvm", nop}, {"_ZN2nn5prepo10PlayReport10SetEventIdEPKc", ret0},
    {"_ZN2nn5prepo10PlayReport5ClearEv", nop}, {"_ZN2nn5prepo10PlayReport4SaveERKNS_7account3UidE", ret0}, {"_ZN2nn5prepo10PlayReport4SaveEv", ret0},
    {"_ZN2nn5prepo10PlayReport3AddEPKcl", ret0}, {"_ZN2nn5prepo10PlayReport3AddEPKcd", ret0}, {"_ZN2nn5prepo10PlayReport3AddEPKcS3_", ret0},
    {"_ZN2nn5prepo10PlayReport3AddEPKcRKNS0_10Any64BitIdE", ret0},
    {"_ZN2nn3err19ApplicationErrorArgC1Ev", nop}, {"_ZN2nn4bcat10InitializeEv", nop}, {"_ZN2nn5album10InitializeEv", nop},
    {"_ZN2nn3web26OfflineHtmlPageReturnValueC1Ev", nop}, {"_ZN2nn3web36ShowOfflineHtmlPageArgWithPlayReportC1EPKc", nop},
    {"_ZN2nn4time39AsyncEnsureNetworkClockAvailabilityTaskC1Ev", nop},
    {"_ZN2nn4util15RelocationTable8RelocateEv", u_relocate}, {"_ZN2nn4util15RelocationTable10UnrelocateEv", u_unrelocate},
    {"_ZN2nn4util16BinaryFileHeader18GetRelocationTableEv", u_get_rlt}, {"_ZNK2nn4util16BinaryFileHeader11IsRelocatedEv", u_is_relocated},
    {"_ZN2nn4util16BinaryFileHeader12SetRelocatedEb", u_set_relocated}, {"_ZNK2nn4util16BinaryFileHeader15IsEndianReverseEv", u_endian_reverse},
    {"_ZN2nn4util16BinaryFileHeader13GetFirstBlockEv", u_first_block}, {"_ZNK2nn4util16BinaryFileHeader13GetFirstBlockEv", u_first_block},
    {"_ZNK2nn4util16BinaryFileHeader12GetAlignmentEv", u_alignment}, {"_ZNK2nn4util16BinaryFileHeader16IsAlignmentValidEv", u_align_valid},
    {"_ZNK2nn4util16BinaryFileHeader16IsSignatureValidEl", u_sig_valid}, {"_ZNK2nn4util16BinaryFileHeader11GetFileSizeEv", u_file_size},
    {"_ZNK2nn4util17BinaryBlockHeader12GetBlockSizeEv", u_block_size},
    {"_ZNK2nn4util16BinaryFileHeader7IsValidEliii", u_bfh_valid},
    {"_ZN2nn6crypto16DecryptAes128CbcEPvmPKvmS3_mS3_m", c_aes_dec}, {"_ZN2nn6crypto16EncryptAes128CbcEPvmPKvmS3_mS3_m", c_aes_enc},
    {"_ZN2nn6crypto36GenerateCryptographicallyRandomBytesEPvm", c_random}, {"_ZN2nn6crypto16GenerateSha1HashEPvmPKvm", c_sha1},
    {"_ZN2nn6crypto6detail10Sha256Impl10InitializeEv", h_sha256_init}, {"_ZN2nn6crypto6detail10Sha256Impl6UpdateEPKvm", h_update},
    {"_ZN2nn6crypto6detail10Sha256Impl7GetHashEPvm", h_get},
    {"_ZN2nn6crypto6detail8Sha1Impl10InitializeEv", h_sha1_init}, {"_ZN2nn6crypto6detail8Sha1Impl6UpdateEPKvm", h_update},
    {"_ZN2nn6crypto6detail8Sha1Impl7GetHashEPvm", h_get},
    {"_ZN2nn6crypto6detail7Md5Impl10InitializeEv", h_md5_init}, {"_ZN2nn6crypto6detail7Md5Impl6UpdateEPKvm", h_update},
    {"_ZN2nn6crypto6detail7Md5Impl7GetHashEPvm", h_get},
    {"_ZN2nn7account10InitializeEv", nop},
    {"_ZN2nn7account19OpenPreselectedUserEPNS0_10UserHandleE", a_open_user}, {"_ZN2nn7account8OpenUserEPNS0_10UserHandleERKNS0_3UidE", a_open_user},
    {"_ZN2nn7account9CloseUserERKNS0_10UserHandleE", nop},
    {"_ZN2nn7account9GetUserIdEPNS0_3UidERKNS0_10UserHandleE", a_get_uid}, {"_ZN2nn7account17GetLastOpenedUserEPNS0_3UidE", a_get_uid},
    {"_ZN2nn7account16ShowUserSelectorEPNS0_3UidERKNS0_21UserSelectionSettingsE", a_get_uid},
    {"_ZN2nn7account11GetNicknameEPNS0_8NicknameERKNS0_3UidE", a_nickname},
    {"_ZN2nn7account12ListAllUsersEPiPNS0_3UidEi", a_list_users}, {"_ZN2nn7account16GetUserExistenceEPbRKNS0_3UidE", a_exists},
    {"_ZN2nn7account32IsNetworkServiceAccountAvailableEPbRKNS0_10UserHandleE", a_nsa_available},
    {"_ZN2nn7account36EnsureNetworkServiceAccountAvailableERKNS0_10UserHandleE", a_nsa_ensure},
    {"_ZN2nn7account26GetNetworkServiceAccountIdEPNS0_23NetworkServiceAccountIdERKNS0_10UserHandleE", a_nsa_id},
    {"_ZN2nn7account16LoadProfileImageEPmPvmRKNS0_3UidE", a_no_network},
    {"_ZN2nn3aoc16ListAddOnContentEPiii", aoc_list},
    {"_ZN2nn8settings12LanguageCode4MakeENS0_8LanguageE", s_lang_make}, {"_ZN2nn8settingseqERKNS0_12LanguageCodeES3_", s_lang_eq},
    {"_ZN2nn3hid13VibrationNode6UpdateEv", nop}, {"_ZN2nn3hid14VibrationMixerC2Ev", vib_ctor}, {"_ZN2nn3hid14VibrationMixerD2Ev", nop},
    {"_ZN2nn3hid15VibrationTargetC1Ev", vib_ctor}, {"_ZN2nn3hid15VibrationTargetD1Ev", nop},
    {"_ZN2nn3hid15VibrationTarget24SetVibrationDeviceHandleERKNS0_21VibrationDeviceHandleE", nop},
    {"_ZN2nn3hid15VibrationTarget26UnsetVibrationDeviceHandleEv", nop},
    {"_ZN2nn3hid23VibrationNodeConnectionC1Ev", vib_ctor}, {"_ZN2nn3hid23VibrationNodeConnectionD1Ev", nop},
    {"_ZN2nn3hid23VibrationNodeConnection7ConnectEPNS0_13VibrationNodeES3_", nop},
    {"_ZN2nn3hid23VibrationNodeConnection13SetModulationERKNS0_19VibrationModulationE", nop},
    {"_ZN2nn3hid15VibrationPlayerC2Ev", vib_ctor}, {"_ZN2nn3hid15VibrationPlayerD2Ev", nop}, {"_ZN2nn3hid15VibrationWriterC1Ev", vib_ctor},
    {"_ZN2nn3hid15VibrationWriter5WriteERKNS0_14VibrationValueE", nop},
    {"_ZN2nn3hid15VibrationPlayer4LoadEPKvm", ret0}, {"_ZN2nn3hid15VibrationPlayer6UnloadEv", nop},
    {"_ZN2nn3hid15VibrationPlayer4PlayEv", nop}, {"_ZN2nn3hid15VibrationPlayer4StopEv", nop},
    {"_ZN2nn3hid15VibrationPlayer7SetLoopEb", nop}, {"_ZN2nn3hid15VibrationPlayer18SetCurrentPositionEi", nop},
    {"_ZN2nn3hid14InitializeNpadEv", nop}, {"_ZN2nn3hid21InitializeTouchScreenEv", nop}, {"_ZN2nn3hid15InitializeMouseEv", nop},
    {"_ZN2nn3hid18InitializeKeyboardEv", nop}, {"_ZN2nn3hid18InitializeDebugPadEv", nop},
    {"_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE", nop},
    {"_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", nop},
    {"_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", nop},
    {"_ZN2nn2os23SetUserExceptionHandlerEPFvPNS0_17UserExceptionInfoEEPvmS2_", nop},
    {"_ZN2nn3err9ErrorCode19GetInvalidErrorCodeEv", ret0},
};
void hle_misc_register(void) {
    register_imports(defs, (int)(sizeof defs / sizeof defs[0]));
    /* nn::hid::VibrationNode::DefaultVibrationSampleInterval (TimeSpan, ns): 5 ms (200 Hz). The vibration thread sleeps
     * this long between updates; the zeroed placeholder made it spin. Rumble itself is off (no-op nodes) until SDL3. */
    int64_t *iv = rt_import_data("_ZN2nn3hid13VibrationNode30DefaultVibrationSampleIntervalE");
    if (iv) *iv = 5000000;
}
