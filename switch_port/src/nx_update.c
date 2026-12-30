/* The game's own updates: see nx_update.h. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL.h>

#include "nx_ed25519.h"
#include "nx_http.h"
#include "nx_platform.h"
#include "nx_product.h"
#include "nx_settings.h"
#include "nx_update.h"
#include "nx_update_install.h"
#include "nx_version_cmp.h"
#ifdef NX_PHONE
#include "nx_android.h"
#include "nx_apk_patch.h"
#endif

#if defined(NX_IOS)
#define PACKAGE "ios" /* (this and the next are not in update.txt: its version is enough, see LookWork) */
#elif defined(NX_MACOS)
#define PACKAGE "macos"
#elif defined(NX_PHONE)
#define PACKAGE "android"
#elif defined(__SWITCH__)
#define PACKAGE "switch"
#elif defined(_WIN32)
#define PACKAGE "windows"
#else
#define PACKAGE "linux"
#endif

#define FIRST_LINE NX_GAME_SLUG " update 1\n"
#define MOST 8192         /* of update.txt */
#define LOOK_FRAME 120    /* of the game's own: nothing slower at its start */
#define RUNS_FRAME 30     /* shown: a new version that gets there runs */
#define PREFIX "update-"  /* the packages, in the data folder */

typedef struct
{
    char version[24], tag[40], name[100], sha256[65];
    NxVersion parsedVersion;
    int code;
    int64_t size; /* 0: none for this system */
#ifdef NX_PHONE
    bool hasPatch;
    char patchName[100], patchSha256[65], targetSha256[65];
    int64_t patchSize;
#endif
} Release;

static struct
{
    SDL_Thread *thread;
    SDL_atomic_t state;
    const char *testUrl;
    char url[600];
    Release release; /* the thread's while LOOKING, then only read */
    NxUpdateHow how;
    NxFetch fetch;
    char text[MOST];
    size_t length;
    unsigned shown, played;
    bool isNew, wentBack;
#ifdef NX_PHONE
    char srcApkPath[700];
    char installedSha256[65];
    char apkPath[700];
    char apkTmpPath[700];
#endif
} U;

static void Set(NxUpdateState state)
{
    SDL_AtomicSet(&U.state, state);
}

static NxUpdateState State(void)
{
    return (NxUpdateState)SDL_AtomicGet(&U.state);
}

/* ── update.txt ───────────────────────────────────────────────────────── */

static bool Bytes(const char *hex, uint8_t *out, int count)
{
    for (int i = 0; i < count; i++)
    {
        unsigned byte;

        if (strspn(hex + 2 * i, "0123456789abcdef") < 2 || sscanf(hex + 2 * i, "%2x", &byte) != 1)
            return false;
        out[i] = (uint8_t)byte;
    }
    return hex[2 * count] == 0;
}

/* A name that can be part of an address and of a file's. */
static bool Plain(const char *s)
{
    return s[0] != 0 && s[0] != '.' && s[strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")] == 0;
}

static bool HasKey(void)
{
    return strcmp(NX_GAME_UPDATE_KEY, "none") != 0;
}

#ifdef NX_PHONE
static bool HashFile(const char *path, char hexOut[65])
{
    FILE *f = fopen(path, "rb");
    uint8_t buf[64 * 1024];
    NxSha256 sha;
    size_t n;

    hexOut[0] = 0;
    if (f == NULL)
        return false;
    NxSha256_Start(&sha);
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    {
        if (NxFetch_Stopped(&U.fetch))
        {
            fclose(f);
            return false;
        }
        NxSha256_Add(&sha, buf, n);
    }
    bool ok = !ferror(f);
    fclose(f);
    if (!ok)
        return false;
    NxSha256_Hex(&sha, hexOut);
    return true;
}
#endif

/* The text (ended by a 0; it is cut up). false, with why: not what it should be. */
static bool Read(char *text, size_t size, Release *r, const char *installedSha256, const char **why)
{
    static const char kSignature[] = "\nsignature ";
    uint8_t key[32], signature[64];
    char *mark, *line, *next, digits[129];

    (void)installedSha256;
    memset(r, 0, sizeof(*r));
    *why = "not an update.txt";
    if (strlen(text) != size || strncmp(text, FIRST_LINE, sizeof(FIRST_LINE) - 1) != 0)
        return false;
    mark = strstr(text, kSignature);
    if (HasKey())
    {
        *why = "not signed";
        if (mark == NULL || size != (size_t)(mark - text) + sizeof(kSignature) - 1 + 128 + 1 || text[size - 1] != '\n')
            return false;
        snprintf(digits, sizeof(digits), "%s", mark + sizeof(kSignature) - 1);
        *why = "not signed with this game's key";
        if (!Bytes(NX_GAME_UPDATE_KEY, key, 32) || !Bytes(digits, signature, 64)
            || !NxEd25519_Good(signature, text, (size_t)(mark - text) + 1, key))
            return false;
    }
    if (mark != NULL)
        mark[1] = 0;
    *why = "a line is not as it should be";
    for (line = text + sizeof(FIRST_LINE) - 1; *line != 0; line = next)
    {
        char word[24], rest[8];
        long long number;
        int used = 0;

        next = strchr(line, '\n');
        if (next == NULL)
            return false;
        *next++ = 0;
        if (sscanf(line, "%23s %n", word, &used) != 1)
            return false;
        if (strcmp(word, "version") == 0)
        {
            if (sscanf(line, "version %23s%7s", r->version, rest) != 1
                || !NxVersion_Parse(r->version, &r->parsedVersion) || !Plain(r->version))
                return false;
        }
        else if (strcmp(word, "code") == 0)
        {
            if (sscanf(line, "code %9d%7s", &r->code, rest) != 1 || r->code <= 0)
                return false;
        }
        else if (strcmp(word, "tag") == 0)
        {
            if (sscanf(line, "tag %39s%7s", r->tag, rest) != 1 || !Plain(r->tag))
                return false;
        }
        else if (strcmp(word, PACKAGE) == 0)
        {
            uint8_t sum[32];

            if (sscanf(line + used, "%lld %64s %99s%7s", &number, r->sha256, r->name, rest) != 3 || number <= 0
                || number >= 0x7fffffff || !Bytes(r->sha256, sum, 32) || !Plain(r->name))
                return false;
            r->size = number;
        }
#ifdef NX_PHONE
        else if (strcmp(word, "android_patch") == 0)
        {
            int fromCode = 0;
            char fromSha[65], pSha[65], tSha[65], pName[100];
            uint8_t sum[32];

            if (sscanf(line + used, "%9d %64s %lld %64s %64s %99s%7s",
                       &fromCode, fromSha, &number, pSha, tSha, pName, rest) != 6
                || fromCode <= 0 || number <= 0 || number >= 0x7fffffff
                || !Bytes(fromSha, sum, 32) || !Bytes(pSha, sum, 32) || !Bytes(tSha, sum, 32) || !Plain(pName))
                return false;
            if (installedSha256 != NULL && installedSha256[0] != 0
                && fromCode == NX_GAME_VERSION_CODE && strcmp(fromSha, installedSha256) == 0)
            {
                r->hasPatch = true;
                r->patchSize = number;
                snprintf(r->patchSha256, sizeof(r->patchSha256), "%s", pSha);
                snprintf(r->targetSha256, sizeof(r->targetSha256), "%s", tSha);
                snprintf(r->patchName, sizeof(r->patchName), "%s", pName);
            }
        }
#endif
        /* (Other systems' packages, and what a later version may add.) */
    }
#ifdef NX_PHONE
    if (r->hasPatch && r->sha256[0] != 0 && strcmp(r->targetSha256, r->sha256) != 0)
        r->hasPatch = false;
#endif
    *why = "something is missing";
    return r->version[0] != 0 && r->code > 0 && r->tag[0] != 0;
}

/* ── Looking ──────────────────────────────────────────────────────────── */

static bool OnHead(void *context, int status, int64_t from, int64_t size)
{
    (void)context, (void)from, (void)size;
    if (status != 200)
        NxLog_Write(NX_LOG_INFO, "update: the server says %d", status);
    return status == 200;
}

static bool OnData(void *context, const void *data, size_t size)
{
    (void)context;
    if (size >= sizeof(U.text) - U.length)
        return false;
    memcpy(U.text + U.length, data, size);
    U.length += size;
    return !NxFetch_Stopped(&U.fetch);
}

static bool Going(void *context)
{
    (void)context;
    return !NxFetch_Stopped(&U.fetch);
}

/* The packages in the data folder that are not newer than this version, nor
 * the latest (0: not known). */
static void DropPackages(int latest)
{
    DIR *dir = opendir(NxPlatform_DataDir());
    struct dirent *entry;

    while (dir != NULL && (entry = readdir(dir)) != NULL)
    {
        int code, used = 0;
        char path[900];

        if ((sscanf(entry->d_name, PREFIX "%d.package%n", &code, &used) != 1 || used == 0)
            && (sscanf(entry->d_name, PREFIX "%d.patch%n", &code, &used) != 1 || used == 0)
            && (sscanf(entry->d_name, PREFIX "%d.apk%n", &code, &used) != 1 || used == 0))
            continue;
        if (code > NX_GAME_VERSION_CODE && (latest == 0 || code == latest))
            continue;
        snprintf(path, sizeof(path), "%s/%s", NxPlatform_DataDir(), entry->d_name);
        remove(path);
    }
    if (dir != NULL)
        closedir(dir);
}

static int LookWork(void *unused)
{
    static const NxHttpSink kSink = {OnHead, OnData, Going, NULL};
    const char *why;
    int result;
    NxVersion thisVer;
    bool hasThisVer = NxVersion_Parse(NX_GAME_VERSION, &thisVer);

    (void)unused;
    U.length = 0;
    result = NxHttp_Get(U.testUrl != NULL ? U.testUrl : NX_GAME_REPOSITORY "/releases/latest/download/update.txt", 0,
                        U.testUrl != NULL, &kSink);
    U.text[U.length] = 0;
    if (result != NX_HTTP_DONE)
    {
        if (result == NX_HTTP_DATE) /* (the screen says it, if the player asked) */
            SDL_AtomicSet(&U.fetch.error, NX_GET_DATE);
        Set(NX_UPDATE_UNKNOWN);
        return 0;
    }
#ifdef NX_PHONE
    U.srcApkPath[0] = 0;
    U.installedSha256[0] = 0;
    if (NxAndroid_SourceApkPath(U.srcApkPath, sizeof(U.srcApkPath)))
        HashFile(U.srcApkPath, U.installedSha256);
    if (!Read(U.text, U.length, &U.release, U.installedSha256, &why))
#else
    if (!Read(U.text, U.length, &U.release, NULL, &why))
#endif
    {
        NxLog_Write(NX_LOG_INFO, "update: the answer is no good: %s", why);
        Set(NX_UPDATE_UNKNOWN);
        return 0;
    }
    NxLog_Write(NX_LOG_INFO, "update: the latest is %s (%d)", U.release.version, U.release.code);
    DropPackages(U.release.code);
    if (U.release.code <= NX_GAME_VERSION_CODE
        || (hasThisVer && NxVersion_Compare(&U.release.parsedVersion, &thisVer) < 0))
    {
        Set(NX_UPDATE_NONE);
        return 0;
    }
    U.how = NX_UPDATE_BY_HAND;
#if !defined(NX_IOS) && !defined(NX_MACOS) /* (an app does not replace itself there: it only says so) */
#ifdef NX_PHONE
    /* Android in-game update ONLY uses incremental patches (never full APK). */
    if (HasKey() && U.release.hasPatch && U.release.patchSize > 0)
    {
        U.how = NX_UPDATE_BY_SYSTEM;
        U.release.size = U.release.patchSize;
        NxLog_Write(NX_LOG_INFO, "update: incremental patch available (%s, %lld bytes)",
                    U.release.patchName, (long long)U.release.patchSize);
    }
    else
        NxLog_Write(NX_LOG_INFO, "update: no matching incremental patch; opening releases page");
#else
    if (HasKey() && U.release.size > 0 && NxInstall_Able())
        U.how = NX_UPDATE_BY_ITSELF;
#endif
#endif
    if (U.how == NX_UPDATE_BY_HAND)
        NxLog_Write(NX_LOG_INFO, "update: this copy cannot replace itself");
    Set(NX_UPDATE_FOUND);
    return 0;
}

/* ── Bringing it ──────────────────────────────────────────────────────── */

/* One of an earlier try, already whole. */
static bool Here(void)
{
    NxSha256 sum;
    char hex[65];
    FILE *f;
    bool good;

    if (NxFetch_FileSize(U.fetch.path) != U.fetch.size || (f = fopen(U.fetch.path, "rb")) == NULL)
        return false;
    SDL_AtomicSet(&U.fetch.state, NX_GET_CHECKING);
    good = NxFetch_Sum(&U.fetch, f, &sum);
    fclose(f);
    NxSha256_Hex(&sum, hex);
    return good && strcmp(hex, U.fetch.sha256) == 0;
}

#ifdef NX_PHONE
static bool PatchGoing(void *ctx)
{
    return !NxFetch_Stopped((NxFetch *)ctx);
}

static bool SynthesizedHere(void)
{
    char hex[65];

    if (NxFetch_FileSize(U.apkPath) <= 0)
        return false;
    SDL_AtomicSet(&U.fetch.state, NX_GET_CHECKING);
    return HashFile(U.apkPath, hex) && strcmp(hex, U.release.targetSha256) == 0;
}
#endif

static int DownloadWork(void *unused)
{
    bool ready = false;

    (void)unused;
#ifdef NX_PHONE
    if (SynthesizedHere())
        ready = true;
    else
    {
        bool patchReady = Here() || (!NxFetch_Stopped(&U.fetch) && NxFetch_Run(&U.fetch));
        if (patchReady)
        {
            char synthSha[65];
            NxPatchResult pr;

            SDL_AtomicSet(&U.fetch.state, NX_GET_CHECKING);
            pr = NxApkPatch_Apply(U.srcApkPath, U.fetch.path, U.apkTmpPath, synthSha, PatchGoing, &U.fetch);
            if (pr == NX_PATCH_OK && strcmp(synthSha, U.release.targetSha256) == 0)
            {
                remove(U.apkPath);
                if (rename(U.apkTmpPath, U.apkPath) == 0)
                {
                    remove(U.fetch.path);
                    ready = true;
                }
                else
                {
                    remove(U.apkTmpPath);
                    SDL_AtomicSet(&U.fetch.error, NX_GET_DISK);
                }
            }
            else
            {
                remove(U.apkTmpPath);
                if (pr != NX_PATCH_STOPPED)
                {
                    SDL_AtomicSet(&U.fetch.error, pr == NX_PATCH_IO_OUT ? NX_GET_DISK : NX_GET_WRONG);
                    NxLog_Write(NX_LOG_INFO, "update: incremental patch apply failed (%d)", (int)pr);
                }
            }
        }
    }
#else
    ready = Here() || (!NxFetch_Stopped(&U.fetch) && NxFetch_Run(&U.fetch));
#endif
    if (ready)
        NxLog_Write(NX_LOG_INFO, "update: %s is ready", U.release.version);
    else
        NxFetch_Rest(&U.fetch);
    Set(ready ? NX_UPDATE_READY : NX_UPDATE_FOUND);
    return 0;
}

#ifndef NX_PHONE
/* (Not before the player says so: until then it is one file, which a later run
 * finds whole.) */
static int InstallWork(void *unused)
{
    (void)unused;
    if (NxInstall_Stage(&U.fetch))
        Set(NX_UPDATE_ENDING);
    else
    {
        NxFetch_Rest(&U.fetch);
        Set(NX_UPDATE_FOUND);
    }
    return 0;
}
#endif

/* ── From the main thread ─────────────────────────────────────────────── */

/* Waits for the thread there was; stopped, it ends in a second at most. */
static void Join(void)
{
    if (U.thread != NULL)
        SDL_WaitThread(U.thread, NULL);
    U.thread = NULL;
    SDL_AtomicSet(&U.fetch.stop, 0);
}

static void Begin(int (*work)(void *), NxUpdateState during, NxUpdateState otherwise)
{
    Join();
    SDL_AtomicSet(&U.fetch.error, NX_GET_NO_ERROR);
    Set(during);
    U.thread = SDL_CreateThread(work, "update", NULL);
    if (U.thread == NULL)
        Set(otherwise);
}

void NxUpdate_SetUrl(const char *url)
{
    U.testUrl = url;
}

void NxUpdate_Start(int argc, char **argv)
{
    NxInstallFound found = NxInstall_Start(argc, argv, NX_GAME_VERSION_CODE);

    U.isNew = found == NX_INSTALL_NEW;
    U.wentBack = found == NX_INSTALL_FAILED;
    DropPackages(0);
}

void NxUpdate_Frame(bool game, bool mayLook)
{
    U.shown++;
    /* (Windows keeps the old program's file while it still ends.) */
    if (U.isNew && U.shown % RUNS_FRAME == 0)
        U.isNew = !NxInstall_Confirm() && U.shown < RUNS_FRAME * 200;
    if (game && U.played <= LOOK_FRAME && U.played++ == LOOK_FRAME && State() == NX_UPDATE_IDLE
        && (U.testUrl != NULL || mayLook) && gNxSettings.updates)
        NxUpdate_Look();
}

void NxUpdate_Look(void)
{
    NxUpdateState state = State();

    if (state <= NX_UPDATE_UNKNOWN && state != NX_UPDATE_LOOKING)
        Begin(LookWork, NX_UPDATE_LOOKING, NX_UPDATE_UNKNOWN);
}

void NxUpdate_Download(void)
{
    if (State() != NX_UPDATE_FOUND || U.how == NX_UPDATE_BY_HAND)
        return;
    Join();
#ifdef NX_PHONE
    if (U.testUrl != NULL)
        snprintf(U.url, sizeof(U.url), "%.*s%s", (int)(strrchr(U.testUrl, '/') + 1 - U.testUrl), U.testUrl, U.release.patchName);
    else
        snprintf(U.url, sizeof(U.url), "%s/releases/download/%s/%s", NX_GAME_REPOSITORY, U.release.tag, U.release.patchName);
    U.fetch.url = U.url, U.fetch.test = U.testUrl != NULL;
    U.fetch.size = U.release.patchSize, U.fetch.sha256 = U.release.patchSha256;
    snprintf(U.fetch.path, sizeof(U.fetch.path), "%s/" PREFIX "%d.patch", NxPlatform_DataDir(), U.release.code);
    snprintf(U.fetch.part, sizeof(U.fetch.part), "%s/" PREFIX "%d.patch.part", NxPlatform_DataDir(), U.release.code);
    snprintf(U.apkPath, sizeof(U.apkPath), "%s/" PREFIX "%d.apk", NxPlatform_DataDir(), U.release.code);
    snprintf(U.apkTmpPath, sizeof(U.apkTmpPath), "%s/" PREFIX "%d.apk.tmp", NxPlatform_DataDir(), U.release.code);
#else
    if (U.testUrl != NULL)
        snprintf(U.url, sizeof(U.url), "%.*s%s", (int)(strrchr(U.testUrl, '/') + 1 - U.testUrl), U.testUrl, U.release.name);
    else
        snprintf(U.url, sizeof(U.url), "%s/releases/download/%s/%s", NX_GAME_REPOSITORY, U.release.tag, U.release.name);
    U.fetch.url = U.url, U.fetch.test = U.testUrl != NULL;
    U.fetch.size = U.release.size, U.fetch.sha256 = U.release.sha256;
    snprintf(U.fetch.path, sizeof(U.fetch.path), "%s/" PREFIX "%d.package", NxPlatform_DataDir(), U.release.code);
    snprintf(U.fetch.part, sizeof(U.fetch.part), "%s/" PREFIX "%d.package.part", NxPlatform_DataDir(), U.release.code);
#endif
    SDL_AtomicSet(&U.fetch.state, NX_GET_CONNECTING);
    NxFetch_Rest(&U.fetch);
    Begin(DownloadWork, NX_UPDATE_COMING, NX_UPDATE_FOUND);
}

void NxUpdate_AskStop(void)
{
    SDL_AtomicSet(&U.fetch.stop, 1);
}

void NxUpdate_Install(void)
{
    if (State() != NX_UPDATE_READY && State() != NX_UPDATE_ASKED)
        return;
#ifdef NX_PHONE
    if (NxAndroid_Install(U.apkPath, U.release.targetSha256))
        Set(NX_UPDATE_ASKED);
#else
    SDL_AtomicSet(&U.fetch.state, NX_GET_CHECKING);
    Begin(InstallWork, NX_UPDATE_COMING, NX_UPDATE_READY);
#endif
}

bool NxUpdate_Ending(void)
{
    return State() == NX_UPDATE_ENDING;
}

NxUpdateStatus NxUpdate_Status(void)
{
    NxUpdateStatus s = {.state = State()};

    s.how = U.how;
    s.get = (NxGetState)SDL_AtomicGet(&U.fetch.state);
    s.error = (NxGetError)SDL_AtomicGet(&U.fetch.error);
    s.have = (uint64_t)SDL_AtomicGet(&U.fetch.have);
#ifdef NX_PHONE
    if (s.state == NX_UPDATE_ASKED || s.state == NX_UPDATE_READY)
    {
        int answer = NxAndroid_InstallAnswer();

        s.refused = answer < 0;
        if (s.state == NX_UPDATE_ASKED && answer != 0) /* no after all, or not done */
            Set(s.state = NX_UPDATE_READY);
    }
#endif
    if (s.state >= NX_UPDATE_FOUND)
        s.version = U.release.version, s.code = U.release.code, s.total = (uint64_t)U.release.size;
    return s;
}

const char *NxUpdate_Newer(void)
{
    return State() >= NX_UPDATE_FOUND ? U.release.version : NULL;
}

bool NxUpdate_WentBack(void)
{
    bool back = U.wentBack;

    U.wentBack = false;
    return back;
}

const char *NxUpdate_Page(void)
{
    return NX_GAME_REPOSITORY "/releases";
}

bool NxUpdate_OpenPage(void)
{
#ifdef __SWITCH__
    return false;
#else
    /* (A run without a window shows nothing to anybody.) */
    return !NxPlatform_Headless() && SDL_OpenURL(NxUpdate_Page()) == 0;
#endif
}

void NxUpdate_Stop(void)
{
    SDL_AtomicSet(&U.fetch.stop, 1);
    Join();
}

void NxUpdate_Finish(void)
{
    if (NxUpdate_Ending())
        NxInstall_Swap(NX_GAME_VERSION_CODE, U.release.code);
}

void NxUpdate_Relaunch(void)
{
    if (NxUpdate_Ending())
        NxInstall_Launch();
}
