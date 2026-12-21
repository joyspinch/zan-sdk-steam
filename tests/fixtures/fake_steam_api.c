/*
 * fake_steam_api.c — 假的 Steamworks 动态库，只用于测试 common/steam 的绑定。
 *
 * 导出与 steam_api_flat.h / steam_api.h 同名、同签名的 C 函数（按公开文档手写，
 * 不含任何 Valve SDK 代码），内部用一个小状态机模拟：
 *   - SteamAPI_InitFlat 成败（环境变量 FAKE_STEAM_INIT=0/1/2/3 → ESteamAPIInitResult）
 *   - 成就/统计必须等 UserStatsReceived_t(1101) 派发后才可写（与真机一致）
 *   - ManualDispatch 回调队列（Overlay 331、StatsReceived 1101、StatsStored 1102、
 *     SteamAPICallCompleted 703、SteamShutdown 704）
 *   - RemoteStorage 用内存表模拟
 * 每次调用追加到 trace，测试用 FakeSteam_Trace() 断言调用顺序。
 *
 * 编译变体：
 *   默认：新 SDK（>=1.61 形态）：InitFlat + SteamUserStats_v013（无 RequestCurrentStats）
 *   -DFAKE_OLD_SDK：旧 SDK 形态：只有 SteamAPI_Init + SteamUserStats_v012 + RequestCurrentStats
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif

/* 与 SDK 一致：Windows 回调结构体 pack(8)，其它平台 pack(4)（VALVE_CALLBACK_PACK_SMALL）。 */
#if defined(_WIN32)
#pragma pack(push, 8)
#else
#pragma pack(push, 4)
#endif
typedef struct { int32_t hSteamUser; int32_t iCallback; uint8_t *pubParam; int32_t cubParam; } CallbackMsg_t;
typedef struct { uint64_t gameID; int32_t eResult; uint64_t steamIDUser; } UserStatsReceived_t;
typedef struct { uint64_t gameID; int32_t eResult; } UserStatsStored_t;
typedef struct { uint8_t bActive; bool bUserInitiated; uint32_t nAppID; uint32_t dwOverlayPID; } GameOverlayActivated_t;
typedef struct { uint64_t hAsyncCall; int32_t iCallback; uint32_t cubParam; } SteamAPICallCompleted_t;
typedef struct { uint8_t unused; } SteamShutdown_t;
#pragma pack(pop)

#define APPID 480u
#define PIPE 7

static char g_trace[65536];
static void tr(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void tr(const char *fmt, ...) {
    size_t n = strlen(g_trace);
    if (n > sizeof(g_trace) - 256) return;
    va_list ap; va_start(ap, fmt);
    vsnprintf(g_trace + n, sizeof(g_trace) - n, fmt, ap);
    va_end(ap);
    strcat(g_trace, ";");
}

/* ---- state ---- */
#define MAXN 64
static char ach_name[MAXN][64]; static bool ach_val[MAXN]; static int ach_n;
static char stat_name[MAXN][64]; static int32_t stat_i[MAXN]; static float stat_f[MAXN]; static bool stat_isf[MAXN]; static int stat_n;
static char file_name[MAXN][128]; static uint8_t *file_data[MAXN]; static int32_t file_len[MAXN]; static int file_n;
static bool g_inited, g_manual, g_stats_ready, g_stats_dirty;
static int g_cloud_enabled = 1;

typedef struct { int id; uint8_t buf[64]; int len; } QItem;
static QItem q[64]; static int qh, qt;
static uint8_t cur_buf[64]; static CallbackMsg_t *cur_out; static bool cur_live;
static uint64_t g_next_call = 1000; static uint64_t g_pending_call; static int g_pending_cb;

static void push(int id, const void *p, int len) {
    if (qt - qh >= 64) return;
    QItem *it = &q[qt++ % 64]; it->id = id; it->len = len; memcpy(it->buf, p, len);
}
static void define_defaults(void) {
    ach_n = 0; stat_n = 0; file_n = 0;
    for (int i = 0; i < 35; i++) { snprintf(ach_name[ach_n], 64, "ACH_%d", i); ach_val[ach_n++] = false; }
    strcpy(ach_name[ach_n], "ACH_WIN"); ach_val[ach_n++] = false;
    strcpy(stat_name[stat_n], "games_played"); stat_isf[stat_n] = false; stat_i[stat_n++] = 0;
    strcpy(stat_name[stat_n], "best_score"); stat_isf[stat_n] = true; stat_f[stat_n++] = 0;
}
static int find_ach(const char *n) { for (int i = 0; i < ach_n; i++) if (n && !strcmp(ach_name[i], n)) return i; return -1; }
static int find_stat(const char *n) { for (int i = 0; i < stat_n; i++) if (n && !strcmp(stat_name[i], n)) return i; return -1; }
static int find_file(const char *n) { for (int i = 0; i < file_n; i++) if (n && !strcmp(file_name[i], n)) return i; return -1; }
static void push_stats_received(int eresult) {
    UserStatsReceived_t r = { APPID, eresult, 76561197960287930ull }; push(1101, &r, sizeof r);
}

/* ---- test controls (not part of Steamworks) ---- */
EXPORT const char *FakeSteam_Trace(void) { return g_trace; }
EXPORT void FakeSteam_ClearTrace(void) { g_trace[0] = 0; }
EXPORT void FakeSteam_Reset(void) {
    g_trace[0] = 0; g_inited = g_manual = g_stats_ready = g_stats_dirty = false; qh = qt = 0; cur_live = false;
    for (int i = 0; i < file_n; i++) free(file_data[i]);
    define_defaults(); g_cloud_enabled = 1;
}
EXPORT void FakeSteam_PushOverlay(int active) { GameOverlayActivated_t o = { (uint8_t)active, true, APPID, 1234 }; push(331, &o, sizeof o); }
EXPORT void FakeSteam_PushShutdown(void) { SteamShutdown_t s = { 0 }; push(704, &s, sizeof s); }
EXPORT void FakeSteam_PushStatsReceived(int eresult) { push_stats_received(eresult); }
EXPORT void FakeSteam_PushCallCompleted(void) {
    g_pending_call = g_next_call++; g_pending_cb = 1102;
    SteamAPICallCompleted_t c = { g_pending_call, 1102, sizeof(UserStatsStored_t) }; push(703, &c, sizeof c);
}
EXPORT int FakeSteam_GetAch(const char *n) { int i = find_ach(n); return i < 0 ? -1 : ach_val[i]; }
EXPORT int FakeSteam_PendingCallbacks(void) { return qt - qh; }
EXPORT void FakeSteam_SetCloudEnabled(int on) { g_cloud_enabled = on; }

/* ---- steam_api.h ---- */
EXPORT bool SteamAPI_RestartAppIfNecessary(uint32_t appId) {
    const char *e = getenv("FAKE_STEAM_RESTART");
    tr("RestartAppIfNecessary(%u)", appId);
    return e && e[0] == '1';
}
#ifndef FAKE_OLD_SDK
/* ESteamAPIInitResult SteamAPI_InitFlat(SteamErrMsg *pOutErrMsg); SteamErrMsg = char[1024] */
EXPORT int32_t SteamAPI_InitFlat(char *err) {
    const char *e = getenv("FAKE_STEAM_INIT");
    int r = e ? atoi(e) : 0;
    tr("InitFlat");
    if (r != 0) { if (err) snprintf(err, 1024, "fake: init failed code %d", r); return r; }
    if (err) err[0] = 0;
    if (ach_n == 0) define_defaults();
    g_inited = true;
    /* SDK >= 1.61：SteamAPI_Init 自动请求当前用户统计，稍后派发 UserStatsReceived_t。 */
    push_stats_received(1);
    return 0;
}
#else
EXPORT bool SteamAPI_Init(void) {
    const char *e = getenv("FAKE_STEAM_INIT");
    tr("Init");
    if (e && atoi(e) != 0) return false;
    if (ach_n == 0) define_defaults();
    g_inited = true; return true;
}
#endif
EXPORT void SteamAPI_Shutdown(void) { tr("Shutdown"); g_inited = false; }
EXPORT int32_t SteamAPI_GetHSteamPipe(void) { tr("GetHSteamPipe"); return g_inited ? PIPE : 0; }
EXPORT void SteamAPI_RunCallbacks(void) { tr("RunCallbacks!"); /* 绑定不应调用：用 ManualDispatch */ }
EXPORT void SteamAPI_ManualDispatch_Init(void) { tr("MD_Init"); g_manual = true; }
EXPORT void SteamAPI_ManualDispatch_RunFrame(int32_t pipe) { tr("MD_RunFrame(%d)", pipe); }
EXPORT bool SteamAPI_ManualDispatch_GetNextCallback(int32_t pipe, CallbackMsg_t *out) {
    if (!g_manual || pipe != PIPE) { tr("MD_GetNext!bad"); return false; }
    if (cur_live) { tr("MD_GetNext!notfreed"); }
    if (qh == qt) return false;
    QItem *it = &q[qh++ % 64];
    memcpy(cur_buf, it->buf, it->len);
    out->hSteamUser = 1; out->iCallback = it->id; out->pubParam = cur_buf; out->cubParam = it->len;
    cur_out = out; cur_live = true;
    if (it->id == 1101) g_stats_ready = ((UserStatsReceived_t *)cur_buf)->eResult == 1;
    tr("MD_GetNext=%d", it->id);
    return true;
}
EXPORT void SteamAPI_ManualDispatch_FreeLastCallback(int32_t pipe) {
    tr("MD_Free"); cur_live = false; memset(cur_buf, 0xCD, sizeof cur_buf);
}
EXPORT bool SteamAPI_ManualDispatch_GetAPICallResult(int32_t pipe, uint64_t hCall, void *pCallback, int cub, int iExpected, bool *pbFailed) {
    tr("MD_GetAPICallResult(%llu,%d,%d)", (unsigned long long)hCall, cub, iExpected);
    if (hCall != g_pending_call || iExpected != g_pending_cb || cub < (int)sizeof(UserStatsStored_t)) { if (pbFailed) *pbFailed = true; return false; }
    UserStatsStored_t s = { APPID, 1 }; memcpy(pCallback, &s, sizeof s);
    if (pbFailed) *pbFailed = false;
    g_pending_call = 0; return true;
}

/* ---- interface accessors (steam_api_flat.h) ---- */
static int k_stats, k_utils, k_apps, k_remote;
#ifndef FAKE_OLD_SDK
EXPORT void *SteamAPI_SteamUserStats_v013(void) { tr("UserStats_v013"); return g_inited ? &k_stats : NULL; }
#else
EXPORT void *SteamAPI_SteamUserStats_v012(void) { tr("UserStats_v012"); return g_inited ? &k_stats : NULL; }
EXPORT bool SteamAPI_ISteamUserStats_RequestCurrentStats(void *self) {
    tr("RequestCurrentStats"); push_stats_received(1); return true;
}
#endif
EXPORT void *SteamAPI_SteamUtils_v010(void) { tr("Utils_v010"); return g_inited ? &k_utils : NULL; }
EXPORT void *SteamAPI_SteamApps_v008(void) { tr("Apps_v008"); return g_inited ? &k_apps : NULL; }
EXPORT void *SteamAPI_SteamRemoteStorage_v016(void) { tr("Remote_v016"); return g_inited ? &k_remote : NULL; }

#define CHECK(self, k) if ((self) != &(k)) { tr("BADSELF"); return 0; }

/* ---- ISteamUserStats ---- */
EXPORT bool SteamAPI_ISteamUserStats_SetAchievement(void *self, const char *n) {
    CHECK(self, k_stats); int i = find_ach(n);
    tr("SetAchievement(%s)%s", n, g_stats_ready ? "" : "!notready");
    if (!g_stats_ready || i < 0) return false;
    ach_val[i] = true; g_stats_dirty = true; return true;
}
EXPORT bool SteamAPI_ISteamUserStats_GetAchievement(void *self, const char *n, bool *out) {
    CHECK(self, k_stats); int i = find_ach(n);
    tr("GetAchievement(%s)", n);
    if (!g_stats_ready || i < 0) return false;
    *out = ach_val[i]; return true;
}
EXPORT bool SteamAPI_ISteamUserStats_ClearAchievement(void *self, const char *n) {
    CHECK(self, k_stats); int i = find_ach(n);
    tr("ClearAchievement(%s)", n);
    if (!g_stats_ready || i < 0) return false;
    ach_val[i] = false; g_stats_dirty = true; return true;
}
EXPORT bool SteamAPI_ISteamUserStats_IndicateAchievementProgress(void *self, const char *n, uint32_t cur, uint32_t max) {
    CHECK(self, k_stats); tr("IndicateProgress(%s,%u,%u)", n, cur, max);
    return g_stats_ready && find_ach(n) >= 0;
}
EXPORT uint32_t SteamAPI_ISteamUserStats_GetNumAchievements(void *self) { CHECK(self, k_stats); return (uint32_t)ach_n; }
EXPORT const char *SteamAPI_ISteamUserStats_GetAchievementName(void *self, uint32_t i) {
    if (self != &k_stats || i >= (uint32_t)ach_n) return ""; return ach_name[i];
}
EXPORT bool SteamAPI_ISteamUserStats_GetStatInt32(void *self, const char *n, int32_t *out) {
    CHECK(self, k_stats); int i = find_stat(n); tr("GetStatInt32(%s)", n);
    if (!g_stats_ready || i < 0 || stat_isf[i]) return false; *out = stat_i[i]; return true;
}
EXPORT bool SteamAPI_ISteamUserStats_GetStatFloat(void *self, const char *n, float *out) {
    CHECK(self, k_stats); int i = find_stat(n); tr("GetStatFloat(%s)", n);
    if (!g_stats_ready || i < 0 || !stat_isf[i]) return false; *out = stat_f[i]; return true;
}
EXPORT bool SteamAPI_ISteamUserStats_SetStatInt32(void *self, const char *n, int32_t v) {
    CHECK(self, k_stats); int i = find_stat(n); tr("SetStatInt32(%s,%d)", n, v);
    if (!g_stats_ready || i < 0 || stat_isf[i]) return false; stat_i[i] = v; g_stats_dirty = true; return true;
}
EXPORT bool SteamAPI_ISteamUserStats_SetStatFloat(void *self, const char *n, float v) {
    CHECK(self, k_stats); int i = find_stat(n); tr("SetStatFloat(%s,%g)", n, v);
    if (!g_stats_ready || i < 0 || !stat_isf[i]) return false; stat_f[i] = v; g_stats_dirty = true; return true;
}
EXPORT bool SteamAPI_ISteamUserStats_StoreStats(void *self) {
    CHECK(self, k_stats); tr("StoreStats");
    if (!g_stats_ready) return false;
    UserStatsStored_t s = { APPID, 1 }; push(1102, &s, sizeof s); g_stats_dirty = false; return true;
}
EXPORT bool SteamAPI_ISteamUserStats_ResetAllStats(void *self, bool achToo) {
    CHECK(self, k_stats); tr("ResetAllStats(%d)", achToo);
    for (int i = 0; i < stat_n; i++) { stat_i[i] = 0; stat_f[i] = 0; }
    if (achToo) for (int i = 0; i < ach_n; i++) ach_val[i] = false;
    return true;
}

/* ---- ISteamUtils / ISteamApps ---- */
EXPORT uint32_t SteamAPI_ISteamUtils_GetAppID(void *self) { CHECK(self, k_utils); return APPID; }
EXPORT bool SteamAPI_ISteamUtils_IsOverlayEnabled(void *self) { CHECK(self, k_utils); tr("IsOverlayEnabled"); return true; }
EXPORT bool SteamAPI_ISteamUtils_IsSteamRunningOnSteamDeck(void *self) { CHECK(self, k_utils); return getenv("FAKE_STEAM_DECK") != NULL; }
EXPORT void SteamAPI_ISteamUtils_SetOverlayNotificationPosition(void *self, int32_t pos) { if (self == &k_utils) tr("SetNotifPos(%d)", pos); }
EXPORT const char *SteamAPI_ISteamApps_GetCurrentGameLanguage(void *self) {
    if (self != &k_apps) return ""; const char *e = getenv("FAKE_STEAM_LANG"); return e ? e : "schinese";
}

/* ---- ISteamRemoteStorage ---- */
EXPORT bool SteamAPI_ISteamRemoteStorage_IsCloudEnabledForAccount(void *self) { CHECK(self, k_remote); return g_cloud_enabled; }
EXPORT bool SteamAPI_ISteamRemoteStorage_IsCloudEnabledForApp(void *self) { CHECK(self, k_remote); return g_cloud_enabled; }
EXPORT bool SteamAPI_ISteamRemoteStorage_FileWrite(void *self, const char *n, const void *data, int32_t len) {
    CHECK(self, k_remote); tr("FileWrite(%s,%d)", n, len);
    if (len < 0 || len > 100 * 1024 * 1024) return false;
    int i = find_file(n);
    if (i < 0) { if (file_n >= MAXN) return false; i = file_n++; snprintf(file_name[i], 128, "%s", n); file_data[i] = NULL; }
    free(file_data[i]); file_data[i] = malloc(len ? len : 1); memcpy(file_data[i], data, len); file_len[i] = len;
    return true;
}
EXPORT int32_t SteamAPI_ISteamRemoteStorage_FileRead(void *self, const char *n, void *data, int32_t cap) {
    CHECK(self, k_remote); int i = find_file(n); tr("FileRead(%s,%d)", n, cap);
    if (i < 0) return 0; int32_t k = file_len[i] < cap ? file_len[i] : cap; memcpy(data, file_data[i], k); return k;
}
EXPORT bool SteamAPI_ISteamRemoteStorage_FileExists(void *self, const char *n) { CHECK(self, k_remote); return find_file(n) >= 0; }
EXPORT int32_t SteamAPI_ISteamRemoteStorage_GetFileSize(void *self, const char *n) { CHECK(self, k_remote); int i = find_file(n); return i < 0 ? 0 : file_len[i]; }
EXPORT bool SteamAPI_ISteamRemoteStorage_FileDelete(void *self, const char *n) {
    CHECK(self, k_remote); int i = find_file(n); tr("FileDelete(%s)", n);
    if (i < 0) return false; free(file_data[i]);
    file_n--; if (i != file_n) { strcpy(file_name[i], file_name[file_n]); file_data[i] = file_data[file_n]; file_len[i] = file_len[file_n]; }
    return true;
}
