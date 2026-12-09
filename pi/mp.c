/* mp.c - SM64pi online play: up to four players, every one a Mario, in the same game.
 *
 * Added to sm64ex by SM64pi's build (pi/apply.sh); not part of sm64ex. The calls into it are in pi/multiplayer.patch.
 *
 * How it works
 *   Lock-step. Every machine runs the whole game itself and only the players' button presses travel, through the
 *   pi-lobby server on pi.munden.org (mp_net.c). A game frame runs once the inputs of all players for it are here,
 *   so all machines compute the same frames from the same inputs. Inputs are sent INPUT_DELAY frames ahead to hide
 *   the trip through the server. A checksum of the game state rides along; a difference is shown as "OUT OF SYNC".
 *
 *   One game, several Marios. The game is written for one Mario (gMarioState, gMarioObject, one camera, one
 *   controller). Each player has a context: their MarioState, Mario object and controller, and their own copy of
 *   the camera's and a few Mario files' private variables (the "mpctx" link section, see the Makefile part of the
 *   patch). mp_ctx() makes one player's context the current one. Each Mario's own code and camera run in their
 *   player's context; every other object runs in the context of the player nearest to it, so enemies chase, talk
 *   to and get grabbed by whoever is closest. The picture is drawn in the local player's context.
 *
 *   Shared and not shared. Coins, stars, keys, lives and the save file (the host's) belong to everyone. Health,
 *   caps and held objects are each player's own. Entering a painting, a door to another area or finishing a star
 *   takes everyone along (the game holds one area at a time). Marios can punch and jump on each other: a short
 *   stun, no health lost (mario_vs_mario). A player who dies comes back next to another player
 *   for one of the shared lives; when none are left everyone is thrown out of the course, as after a death.
 *
 *   Nothing that the game depends on may come from drawing. The original game moves a few things while it draws
 *   (animation frames, what a model carries, where a held object sits, which room Mario is in, paintings), and
 *   every player draws from another camera. Online those are done in the game step, or from the same Mario on
 *   every machine: mp_objects_done(), mp_after_mario_update(), mp_geo_sim_object(), mp_painting_mario().
 *
 *   Same start for all. When the host starts the game every machine restarts the game program (exec, keeping the
 *   connection), so all begin from the very same state, with the host's save file sent through the lobby.
 *
 * In the game: pause, R (options), ONLINE PLAY. During an online game L (Back / Select on a pad) opens its menu.
 *
 * Environment (testing): SM64_MP_SERVER=host[:port] (default pi.munden.org:27007), SM64_MP_NAME, SM64_MP_AUTO=host[:players]
 * or join (go through the lobby unattended), SM64_MP_BOT=seed (random button presses), SM64_MP_LOG=file (per-frame
 * checksums), SM64_MP_TRACE=from:to (those frames in full), SM64_MP_LEVEL=n (start there), SM64_MP_TESTSTAR=frame (a
 * star drops onto the first player), SM64_MP_DELAY=frames.
 */
#include "mp.h"
#include "sm64.h"
#include "gfx_dimensions.h"
#include "audio/external.h"
#include "engine/behavior_script.h"
#include "engine/math_util.h"
#include "engine/surface_collision.h"
#include "game/area.h"
#include "game/camera.h"
#include "game/game_init.h"
#include "game/ingame_menu.h"
#include "game/interaction.h"
#include "game/level_update.h"
#include "game/mario.h"
#include "game/object_helpers.h"
#include "game/object_list_processor.h"
#include "game/platform_displacement.h"
#include "game/print.h"
#include "game/save_file.h"
#include "game/segment2.h"
#include "game/sound_init.h"
#include "pc/cheats.h"
#include "pc/cliopts.h"
#include "pc/configfile.h"
#include "pc/pc_main.h"

#if !defined(_WIN32) && !defined(TARGET_WEB)
#define MP_ENABLED 1
#endif

#ifdef MP_ENABLED

#include <dirent.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "game/main.h"
#include "behavior_data.h"
#include "mp_net.h"

#define WARP_TYPE_NOT_WARPING 0     /* level_update.c */
extern u16 gRandomSeed16;
extern struct SaveBuffer gSaveBuffer;

#define MP_SIM_VERSION "sm64pi-mp-1"      /* bump when a change makes two builds play differently */
#define SETTINGS_VER 1
#define INPUT_DELAY 3                     /* frames between pressing and acting (100 ms) */
#define RING 256
#define HASH_EVERY 8
#define PLAY_MODE_NORMAL 0
#define PLAY_MODE_PAUSED 2

void game_loop_one_iteration(void);
void osContGetReadData(OSContPad *pad);
extern s16 gDialogID;
extern s16 gMenuMode;
extern struct Object *gMarioPlatform;
extern u8 __start_mpctx[], __stop_mpctx[];        /* the per-player variables (objcopy in the Makefile) */

s32 gMpActive = 0;
struct Controller gMpControllers[MP_MAX];
struct MarioBodyState gMpBodyStates[MP_MAX];

typedef struct { u16 b; s8 x, y; } In;

static struct {
    /* the match */
    s32 count, local, owner, cur, heavy;
    u32 seed;
    u8 settings[NET_MAX_SETTINGS];
    s32 settings_len, delay, is_host, file_num;
    struct {
        s32 in_game;                      /* still playing (not dropped) */
        char name[NET_NAME_LEN + 1];
        struct Object *obj, *platform;
        s16 room;
        s32 respawn;                      /* frames until this player comes back, 0: alive */
        s32 stun_rest;                    /* frames until another Mario can knock this one over again */
        s32 last_frame, drop_at;          /* newest input frame we hold; first frame without this player (-1: none) */
        In ring[RING];
        u8 *heavy;                        /* this player's copy of the mpctx section */
        struct Camera cam;
        s32 cam_ok;
        struct { u32 frame, hash; } peer_hash[8];
    } p[MP_MAX];
    u32 frame;                            /* the game frame that runs next */
    s32 skip_render;
    s32 warp_player, trans_player, pass_death;
    u64 stall_since;
    /* checksums */
    u32 h_mario, h_cam, h_obj, h_glob;
    struct { u32 frame, hash; } my_hash[64];
    u32 hash_frame, hash_value;
    s32 desync;
    FILE *log;
    /* render */
    s32 in_render;
    u8 obj_player[OBJECT_POOL_CAPACITY];
} M;

static char **sArgv;
static const char *sServerHost = NET_HOST;
static char sServerHostBuf[128];
static int sServerPort = NET_PORT;
static char sName[NET_NAME_LEN + 1];
static u32 sBuildId;
static u32 sFxSeed = 0x2545F491;
static s32 sBot = -1, sAutoMode, sAutoPlayers = 2;
static u32 sBotState;

static u64 now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64) ts.tv_sec * 1000u + (u64) ts.tv_nsec / 1000000u;
}

static u32 fnv(u32 h, const void *data, s32 n) {
    const u8 *p = data;
    while (n-- > 0) { h ^= *p++; h *= 16777619u; }
    return h;
}

/* ------------------------------------------------------------------------------------------------ contexts */

static void heavy_save(s32 p) {
    if (p < 0) return;
    memcpy(M.p[p].heavy, __start_mpctx, (size_t)(__stop_mpctx - __start_mpctx));
    if (gCurrentArea != NULL && gCurrentArea->camera != NULL) { M.p[p].cam = *gCurrentArea->camera; M.p[p].cam_ok = 1; }
}

static void heavy_load(s32 p) {
    memcpy(__start_mpctx, M.p[p].heavy, (size_t)(__stop_mpctx - __start_mpctx));
    if (gCurrentArea != NULL && gCurrentArea->camera != NULL && M.p[p].cam_ok) *gCurrentArea->camera = M.p[p].cam;
}

/* Make player p the one the game's single-Mario code works on. */
static void mp_ctx(s32 p) {
    if (M.cur >= 0) {
        M.p[M.cur].platform = gMarioPlatform;
        M.p[M.cur].room = gMarioCurrentRoom;
    }
    M.cur = p;
    gMarioState = &gMarioStates[p];
    gMarioObject = M.p[p].obj;
    gPlayer1Controller = &gMpControllers[p];
    gPlayer3Controller = &gMpControllers[p];
    gMarioPlatform = M.p[p].platform;
    gMarioCurrentRoom = M.p[p].room;
    if (M.heavy != p) {
        struct Object *boss = gSecondCameraFocus;      /* set by the boss himself, for every player's camera */
        heavy_save(M.heavy);
        heavy_load(p);
        gSecondCameraFocus = boss;
        M.heavy = p;
    }
}

static s32 first_in_game(void) {
    for (s32 i = 0; i < MP_MAX; i++) if (M.p[i].in_game) return i;
    return 0;
}

static void mp_rest(void) {
    if (!M.p[M.owner].in_game) M.owner = first_in_game();
    mp_ctx(M.owner);
}

s32 mp_first(void) {
    if (!gMpActive) return 0;
    s32 i = first_in_game();
    mp_ctx(i);
    return i;
}

s32 mp_next(s32 i) {
    if (!gMpActive) return -1;
    for (i++; i < MP_MAX; i++) if (M.p[i].in_game) { mp_ctx(i); return i; }
    mp_rest();
    return -1;
}

s32 mp_cur(void) { return gMpActive ? M.cur : 0; }

/* For a screen that belongs to everyone (choosing the star of a course): one pad made of all the players' pads. It
 * stays until the next player is made current. */
void mp_merge_controllers(void) {
    static struct Controller all;
    if (!gMpActive) return;
    memset(&all, 0, sizeof all);
    for (s32 i = 0; i < MP_MAX; i++) {
        const struct Controller *c = &gMpControllers[i];
        if (!M.p[i].in_game) continue;
        all.buttonDown |= c->buttonDown;
        all.buttonPressed |= c->buttonPressed;
        if (all.rawStickX == 0 && all.rawStickY == 0 && (c->rawStickX != 0 || c->rawStickY != 0)) {
            all.rawStickX = c->rawStickX; all.rawStickY = c->rawStickY;
            all.stickX = c->stickX; all.stickY = c->stickY; all.stickMag = c->stickMag;
        }
    }
    gPlayer1Controller = &all;
    gPlayer3Controller = &all;
}

s32 mp_player_of(struct Object *o) {
    if (!gMpActive) return o != NULL && o == gMarioObject ? 0 : -1;
    for (s32 i = 0; i < MP_MAX; i++) if (M.p[i].in_game && M.p[i].obj == o && o != NULL) return i;
    return -1;
}

struct MarioState *mp_state_of(struct Object *o) {
    s32 p = gMpActive ? mp_player_of(o) : -1;
    return p >= 0 ? &gMarioStates[p] : gMarioState;
}

void mp_share(struct MarioState *from) {
    if (!gMpActive) return;
    for (s32 i = 0; i < MP_MAX; i++) {
        struct MarioState *m = &gMarioStates[i];
        if (m == from || !M.p[i].in_game) continue;
        m->numCoins = from->numCoins;
        m->numStars = from->numStars;
        m->numKeys = from->numKeys;
        m->numLives = from->numLives;
    }
}

/* A course was left after a death: everyone arrives with the "died" action, the life is taken once. */
void mp_lose_life(struct MarioState *m) {
    if (!gMpActive || m == &gMarioStates[first_in_game()]) m->numLives--;
    if (gMpActive) mp_share(&gMarioStates[first_in_game()]);
}

void mp_set_owner_cur(void) { if (gMpActive && M.cur >= 0) M.owner = M.cur; }

/* The player an object deals with: the nearest one, but it does not let go of a player it is busy with, and does not
 * flip between two players that are about equally far. */
static s32 nearest_player(struct Object *o) {
    s32 idx = (s32)(o - gObjectPool), best = -1, prev;
    f32 best_d = 0, prev_d = 0;
    if (idx < 0 || idx >= OBJECT_POOL_CAPACITY) return M.owner;
    prev = M.obj_player[idx];
    for (s32 i = 0; i < MP_MAX; i++) {
        struct Object *po = M.p[i].obj;
        if (!M.p[i].in_game || po == NULL) continue;
        f32 dx = po->oPosX - o->oPosX, dy = po->oPosY - o->oPosY, dz = po->oPosZ - o->oPosZ;
        f32 d = dx * dx + dy * dy + dz * dz;
        if (M.p[i].respawn > 0) d += 1.0e12f;                         /* someone who is out for the moment comes last */
        if (best < 0 || d < best_d) { best = i; best_d = d; }
        if (i == prev) prev_d = d;
    }
    if (best < 0) return M.owner;
    if (prev < MP_MAX && prev != best && M.p[prev].in_game && M.p[prev].obj != NULL) {
        struct MarioState *m = &gMarioStates[prev];
        if (m->heldObj == o || m->riddenObj == o
            || ((m->action & ACT_GROUP_MASK) == ACT_GROUP_CUTSCENE && (m->interactObj == o || m->usedObj == o))
            || best_d > 0.7f * prev_d) best = prev;
    }
    M.obj_player[idx] = (u8) best;
    return best;
}

void mp_obj_begin(struct Object *o) {
    if (!gMpActive) return;
    s32 p = mp_player_of(o);
    mp_ctx(p >= 0 ? p : nearest_player(o));
}

void mp_obj_end(void) { if (gMpActive) mp_share(gMarioState); }

/* ------------------------------------------------------------------------------------------------ checksums */

static s32 sTestStar;
static u32 sTrace0 = 1, sTrace1;      /* SM64_MP_TRACE=from:to - these frames in full in the log */
#define TRACING (M.log != NULL && M.frame >= sTrace0 && M.frame <= sTrace1)

static void hash_mario(struct MarioState *m) {
    u32 h = M.h_mario;
    if (TRACING) fprintf(M.log, "  mario%d pos %.9g %.9g %.9g vel %.9g %.9g %.9g fv %.9g yaw %d act %08x st %d t %d hp %x fl %x anim %d in %04x %d %d rng %u\n",
        (int)(m - gMarioStates), m->pos[0], m->pos[1], m->pos[2], m->vel[0], m->vel[1], m->vel[2], m->forwardVel, m->faceAngle[1], m->action,
        m->actionState, m->actionTimer, m->health, m->flags, m->marioObj ? m->marioObj->header.gfx.unk38.animFrame : -1,
        m->controller->buttonDown, m->controller->rawStickX, m->controller->rawStickY, gRandomSeed16);
    h = fnv(h, m->pos, sizeof m->pos); h = fnv(h, m->vel, sizeof m->vel); h = fnv(h, m->faceAngle, sizeof m->faceAngle);
    h = fnv(h, &m->action, 4); h = fnv(h, &m->actionState, 2); h = fnv(h, &m->actionTimer, 2); h = fnv(h, &m->actionArg, 4);
    h = fnv(h, &m->forwardVel, 4); h = fnv(h, &m->health, 2); h = fnv(h, &m->flags, 4);
    h = fnv(h, &m->numCoins, 2); h = fnv(h, &m->numStars, 2); h = fnv(h, &m->numLives, 1); h = fnv(h, &m->hurtCounter, 1);
    h = fnv(h, &m->capTimer, 2); h = fnv(h, &m->invincTimer, 2);
    if (m->marioObj != NULL) h = fnv(h, &m->marioObj->header.gfx.unk38.animFrame, 2);
    M.h_mario = h;
}

static void hash_objects(void) {
    u32 h = M.h_obj;
    for (s32 i = 0; i < OBJECT_POOL_CAPACITY; i++) {
        struct Object *o = &gObjectPool[i];
        if (o->activeFlags == ACTIVE_FLAG_DEACTIVATED) continue;
        h = fnv(h, &i, 2);
        h = fnv(h, &o->activeFlags, 2);
        h = fnv(h, &o->oPosX, 12); h = fnv(h, &o->oVelX, 12); h = fnv(h, &o->oForwardVel, 4);
        h = fnv(h, &o->oMoveAngleYaw, 4); h = fnv(h, &o->oFaceAngleYaw, 4);
        h = fnv(h, &o->oAction, 4); h = fnv(h, &o->oSubAction, 4); h = fnv(h, &o->oTimer, 4);
        h = fnv(h, &o->oInteractStatus, 4); h = fnv(h, &o->oHealth, 4); h = fnv(h, &o->oHeldState, 4);
        h = fnv(h, &o->header.gfx.unk38.animFrame, 2);
        if (TRACING) fprintf(M.log, "  obj%d bhv %ld pos %.9g %.9g %.9g vel %.9g %.9g %.9g fv %.9g yaw %d act %d sub %d t %d int %x anim %d af %x\n", i,
            (long)((const uintptr_t *) o->behavior - (const uintptr_t *) bhvMario), o->oPosX, o->oPosY, o->oPosZ, o->oVelX, o->oVelY, o->oVelZ,
            o->oForwardVel, o->oMoveAngleYaw, o->oAction, o->oSubAction, o->oTimer, o->oInteractStatus, o->header.gfx.unk38.animFrame, o->activeFlags);
    }
    if (TRACING) fprintf(M.log, "  rng %u\n", gRandomSeed16);
    M.h_obj = h;
}

static void hash_camera(void) {
    u32 h = M.h_cam;
    h = fnv(h, gLakituState.pos, 12); h = fnv(h, gLakituState.focus, 12); h = fnv(h, &gLakituState.yaw, 2);
    if (gCurrentArea != NULL && gCurrentArea->camera != NULL) {
        h = fnv(h, &gCurrentArea->camera->mode, 1); h = fnv(h, &gCurrentArea->camera->cutscene, 1);
        h = fnv(h, &gCurrentArea->camera->yaw, 2);
    }
    h = fnv(h, &gCameraMovementFlags, 2);
    if (TRACING && gCurrentArea != NULL && gCurrentArea->camera != NULL) {
        struct Camera *c = gCurrentArea->camera;
        fprintf(M.log, "  cam%d pos %.9g %.9g %.9g foc %.9g %.9g %.9g yaw %d mode %d cut %d cyaw %d flags %x sel %x cpos %.9g %.9g %.9g cfoc %.9g %.9g %.9g goal %.9g %.9g %.9g room %d\n",
            M.cur, gLakituState.pos[0], gLakituState.pos[1], gLakituState.pos[2], gLakituState.focus[0], gLakituState.focus[1], gLakituState.focus[2],
            gLakituState.yaw, c->mode, c->cutscene, c->yaw, (u16) gCameraMovementFlags, (u16) sSelectionFlags, c->pos[0], c->pos[1], c->pos[2],
            c->focus[0], c->focus[1], c->focus[2], gLakituState.goalPos[0], gLakituState.goalPos[1], gLakituState.goalPos[2], gMarioCurrentRoom);
    }
    M.h_cam = h;
}

static void hash_frame_end(void) {
    u32 h = 2166136261u, f = M.frame;
    M.h_glob = fnv(M.h_glob, &gRandomSeed16, 2);
    M.h_glob = fnv(M.h_glob, &gGlobalTimer, 4);
    M.h_glob = fnv(M.h_glob, &gCurrLevelNum, 2);
    M.h_glob = fnv(M.h_glob, &gCurrAreaIndex, 2);
    M.h_glob = fnv(M.h_glob, &sCurrPlayMode, 2);
    M.h_glob = fnv(M.h_glob, &gTimeStopState, 4);
    M.h_glob = fnv(M.h_glob, &gHudDisplay.timer, 2);
    M.h_glob = fnv(M.h_glob, &gDialogID, 2);
    M.h_glob = fnv(M.h_glob, &gMenuMode, 2);
    h = fnv(h, &M.h_mario, 4); h = fnv(h, &M.h_cam, 4); h = fnv(h, &M.h_obj, 4); h = fnv(h, &M.h_glob, 4);
    if (M.log) {
        fprintf(M.log, "%u all=%08x mario=%08x cam=%08x obj=%08x glob=%08x lvl=%d area=%d lives=%d coins=%d stars=%d\n", f, h, M.h_mario, M.h_cam, M.h_obj, M.h_glob,
            gCurrLevelNum, gCurrAreaIndex, gMarioStates[first_in_game()].numLives, gMarioStates[first_in_game()].numCoins, gMarioStates[first_in_game()].numStars);
        if ((f & 63) == 0) fflush(M.log);
    }
    if (f % HASH_EVERY == 0) {
        M.my_hash[(f / HASH_EVERY) % 64].frame = f;
        M.my_hash[(f / HASH_EVERY) % 64].hash = h;
        M.hash_frame = f;
        M.hash_value = h;
        for (s32 p = 0; p < MP_MAX; p++) for (s32 k = 0; k < 8; k++)
            if (p != M.local && M.p[p].in_game && M.p[p].peer_hash[k].hash != 0 && M.p[p].peer_hash[k].frame == f && M.p[p].peer_hash[k].hash != h && !M.desync) {
                M.desync = 1;
                fprintf(stderr, "mp: OUT OF SYNC with player %d at frame %u (mine %08x, theirs %08x)\n", p, f, h, M.p[p].peer_hash[k].hash);
            }
    }
    M.h_mario = M.h_cam = M.h_obj = M.h_glob = 2166136261u;
}

/* ------------------------------------------------------------------------------------------------ the game side */

/* Marios can punch each other and jump on each other's heads: no health lost, the one hit is knocked over or
 * flattened for a moment. All hits of a step are found first and then dealt, so two who punch at once both fall. */
#define STUN_REST 45

static s32 can_fight(s32 p) {
    struct MarioState *m = &gMarioStates[p];
    return M.p[p].in_game && M.p[p].obj != NULL && M.p[p].respawn == 0 && m->marioObj == M.p[p].obj && m->health >= 0x100
        && !(m->action & ACT_FLAG_INTANGIBLE) && (m->action & ACT_GROUP_MASK) != ACT_GROUP_CUTSCENE;
}

static void mario_vs_mario(void) {
    u32 hit[MP_MAX][MP_MAX];
    s32 any = 0;
    for (s32 b = 0; b < MP_MAX; b++) if (M.p[b].stun_rest > 0) M.p[b].stun_rest--;
    if (gTimeStopState & TIME_STOP_ACTIVE) return;
    memset(hit, 0, sizeof hit);
    for (s32 a = 0; a < MP_MAX; a++) {
        if (!can_fight(a)) continue;
        for (s32 b = 0; b < MP_MAX; b++) {
            struct MarioState *ma = &gMarioStates[a], *mb = &gMarioStates[b];
            if (b == a || !can_fight(b) || M.p[b].stun_rest > 0) continue;
            if ((mb->action & ACT_FLAG_INVULNERABLE) || (mb->action & ACT_GROUP_MASK) == ACT_GROUP_AUTOMATIC) continue;
            f32 dx = ma->pos[0] - mb->pos[0], dy = ma->pos[1] - mb->pos[1], dz = ma->pos[2] - mb->pos[2];
            if (dx * dx + dz * dz > 90.0f * 90.0f || dy > 160.0f || dy < -160.0f) continue;
            hit[a][b] = mp_mario_attack(ma, mb);
            any |= hit[a][b] != 0;
        }
    }
    if (!any) return;
    for (s32 b = 0; b < MP_MAX; b++) {
        for (s32 a = 0; a < MP_MAX; a++) {
            if (hit[a][b] == 0) continue;
            mp_ctx(b);
            mp_mario_stun(&gMarioStates[a], &gMarioStates[b], hit[a][b]);
            M.p[b].stun_rest = STUN_REST;
            if (M.log) fprintf(M.log, "  hit: player %d by player %d (%x)\n", b + 1, a + 1, hit[a][b]);
            break;
        }
    }
}

void mp_objects_done(void) {
    if (!gMpActive) return;
    mario_vs_mario();
    if (sTestStar > 0 && M.frame >= (u32) sTestStar && gMarioStates[first_in_game()].marioObj != NULL) {
        /* testing (SM64_MP_TESTSTAR=frame): a star drops onto the first player */
        struct Object *star = spawn_object(gMarioStates[first_in_game()].marioObj, MODEL_STAR, bhvStar);
        star->oPosY += 40.0f;
        sTestStar = 0;
    }
    mp_rest();
    /* Animations move on while things are drawn, and not every machine draws on every step: do it here. */
    for (s32 i = 0; i < OBJECT_POOL_CAPACITY; i++) {
        struct Object *o = &gObjectPool[i];
        struct GraphNodeObject_sub *a = &o->header.gfx.unk38;
        if (o->activeFlags == ACTIVE_FLAG_DEACTIVATED || a->curAnim == NULL) continue;
        if (!(o->header.gfx.node.flags & GRAPH_RENDER_HAS_ANIMATION)) continue;
        if (!(o->header.gfx.node.flags & GRAPH_RENDER_ACTIVE) && o->oHeldState == HELD_FREE) continue;
        a->animFrame = geo_update_animation_frame(a, &a->animFrameAccelAssist);
        a->animTimer = gAreaUpdateCounter;
    }
    /* and so do the things a model carries (see MP_GEO_WRITES in mp.h) */
    for (s32 i = 0; i < OBJECT_POOL_CAPACITY; i++) {
        struct Object *o = &gObjectPool[i];
        if (o->activeFlags == ACTIVE_FLAG_DEACTIVATED || o->prevObj == NULL) continue;
        if (!(o->header.gfx.node.flags & GRAPH_RENDER_ACTIVE) || o->header.gfx.sharedChild == NULL) continue;
        mp_geo_sim_object(o);
    }
    hash_objects();
}

/* end of a Mario's own update, in that player's context */
void mp_after_mario_update(void) {
    struct MarioState *m = gMarioState;
    struct Surface *floor = NULL;
    if (!gMpActive || m->marioObj == NULL) return;
    /* Where a held object sits is worked out while Mario is drawn, from the camera of whoever looks at him. That is
     * different on every machine, so here it is simply in front of him. */
    m->marioBodyState->heldObjLastPosition[0] = m->pos[0] + 55.0f * sins(m->faceAngle[1]);
    m->marioBodyState->heldObjLastPosition[1] = m->pos[1] + 45.0f;
    m->marioBodyState->heldObjLastPosition[2] = m->pos[2] + 55.0f * coss(m->faceAngle[1]);
    /* the room this Mario is in (the game sets it while drawing, for the one Mario it has) */
    gFindFloorIncludeSurfaceIntangible = TRUE;
    find_floor(m->marioObj->oPosX, m->marioObj->oPosY, m->marioObj->oPosZ, &floor);
    if (floor != NULL) gMarioCurrentRoom = floor->room;
    /* and what the game changes on Mario's body while it draws him */
    {
        struct MarioBodyState *b = m->marioBodyState;
        if ((b->punchState & 0x3F) > 0) b->punchState -= 1;
        if (m->action != ACT_BUTT_SLIDE && m->action != ACT_HOLD_BUTT_SLIDE && m->action != ACT_WALKING
            && m->action != ACT_RIDING_SHELL_GROUND) vec3s_set(b->torsoAngle, 0, 0, 0);
        if (!(m->action & ACT_FLAG_WATER_OR_TEXT)) vec3s_set(b->headAngle, 0, 0, 0);
    }
    mp_share(m);
    hash_mario(m);
}

void mp_on_player_spawned(struct SpawnInfo *info, struct Object *o) {
    if (!gMpActive) return;
    s32 p = (s32)(info - gPlayerSpawnInfos);
    if (p < 0 || p >= MP_MAX) return;
    M.p[p].obj = o;
    M.p[p].platform = NULL;
    gMarioStates[p].marioObj = o;
    gMarioObject = M.p[M.cur].obj;
    gMarioPlatform = NULL;
}

/* Give every player a spawn point next to player 1's (side by side where there is level floor, else the same spot). */
struct SpawnInfo *mp_prepare_spawn_infos(void) {
    if (!gMpActive) return gMarioSpawnInfo;
    struct SpawnInfo *head = NULL, *prev = NULL;
    static const s16 side[MP_MAX] = { 0, 110, -110, 220 };
    s16 yaw = gPlayerSpawnInfos[0].startAngle[1];
    for (s32 i = 0; i < MP_MAX; i++) {
        struct SpawnInfo *s = &gPlayerSpawnInfos[i];
        if (i > 0) {
            *s = gPlayerSpawnInfos[0];
            if (gCurrentArea != NULL) {
                struct Surface *f0 = NULL, *f1 = NULL;
                f32 x = s->startPos[0] + side[i] * coss(yaw), y = s->startPos[1], z = s->startPos[2] - side[i] * sins(yaw);
                f32 h0 = find_floor(s->startPos[0], y + 80.0f, s->startPos[2], &f0), h1 = find_floor(x, y + 80.0f, z, &f1);
                f32 wx = x, wy = y, wz = z;
                if (f0 != NULL && f1 != NULL && f1->object == NULL && absf(h1 - h0) < 60.0f && !f32_find_wall_collision(&wx, &wy, &wz, 60.0f, 50.0f)) {
                    s->startPos[0] = (s16) x;
                    s->startPos[2] = (s16) z;
                }
            }
        }
        s->next = NULL;
        if (!M.p[i].in_game) continue;
        if (prev != NULL) prev->next = s; else head = s;
        prev = s;
    }
    return head != NULL ? head : gMarioSpawnInfo;
}

/* An area was just loaded and its camera made, in the current context: everyone starts from that camera. */
void mp_on_area_loaded(void) {
    if (!gMpActive) return;
    heavy_save(M.heavy);
    for (s32 i = 0; i < MP_MAX; i++) {
        if (i == M.heavy) continue;
        memcpy(M.p[i].heavy, M.p[M.heavy].heavy, (size_t)(__stop_mpctx - __start_mpctx));
        M.p[i].cam = M.p[M.heavy].cam;
        M.p[i].cam_ok = M.p[M.heavy].cam_ok;
    }
}

void mp_on_objects_cleared(void) {
    if (!gMpActive) return;
    for (s32 i = 0; i < MP_MAX; i++) { M.p[i].obj = NULL; M.p[i].platform = NULL; M.p[i].room = 0; M.p[i].cam_ok = 0; }
    gMarioPlatform = NULL;
}

void mp_on_init_mario(void) { if (gMpActive && M.cur >= 0) M.p[M.cur].respawn = 0; }

void mp_platform_displacement(s32 apply) {
    s32 i;
    MP_FOR_EACH_PLAYER(i) {
        if (apply) apply_mario_platform_displacement();
        else update_mario_platform();
    }
}

void mp_update_cameras(void) {
    s32 i;
    if (gCurrentArea == NULL || gCurrentArea->camera == NULL) return;
    MP_FOR_EACH_PLAYER(i) {
        update_camera(gCurrentArea->camera);
        if (gMpActive) hash_camera();
    }
}

void mp_camera_flags_all(s32 set, s32 clear) {
    s32 i;
    MP_FOR_EACH_PLAYER(i) {
        gCameraMovementFlags |= set;
        gCameraMovementFlags &= ~clear;
    }
}

/* The current player moved everyone's area (an instant warp): the others are put next to them. */
void mp_regroup(void) {
    if (!gMpActive) return;
    s32 lead = M.cur;
    struct MarioState *lm = &gMarioStates[lead];
    for (s32 i = 0; i < MP_MAX; i++) {
        struct MarioState *m = &gMarioStates[i];
        if (i == lead || !M.p[i].in_game || m->marioObj == NULL) continue;
        mp_ctx(i);
        f32 dx = lm->pos[0] - m->pos[0], dy = lm->pos[1] - m->pos[1], dz = lm->pos[2] - m->pos[2];
        vec3f_copy(m->pos, lm->pos);
        m->marioObj->oPosX = m->pos[0]; m->marioObj->oPosY = m->pos[1]; m->marioObj->oPosZ = m->pos[2];
        m->area = gCurrentArea;
        warp_camera(dx, dy, dz);
    }
    mp_ctx(lead);
}

/* ---- dying: the player comes back instead of the level ending for everyone ---- */

s32 mp_player_died(struct MarioState *m, UNUSED s32 warpOp) {
    if (!gMpActive || M.pass_death) return -1;
    s32 p = (s32)(m - gMarioStates);
    if (p < 0 || p >= MP_MAX) return -1;
    if (M.p[p].respawn == 0) {
        M.p[p].respawn = 21;
        m->invincTimer = -1;
    }
    return M.p[p].respawn - 1;                 /* 20 on the first call: the caller's cue for the falling scream */
}

static void respawn_player(s32 p) {
    struct MarioState *m = &gMarioStates[p];
    s32 buddy = -1;
    mp_ctx(p);
    if (m->numLives <= 0) {
        /* no lives left: everyone leaves the course the way a death does, and the count starts over */
        m->numLives = 5;
        mp_share(m);
        M.pass_death = 1;
        level_trigger_warp(m, WARP_OP_DEATH);
        M.pass_death = 0;
        return;
    }
    m->numLives--;
    mp_share(m);
    for (s32 i = 0; i < MP_MAX && buddy < 0; i++) {
        struct MarioState *b = &gMarioStates[i];
        if (i == p || !M.p[i].in_game || M.p[i].respawn > 0 || b->marioObj == NULL || b->floor == NULL || b->health < 0x100) continue;
        if ((b->action & (ACT_FLAG_AIR | ACT_FLAG_SWIMMING | ACT_FLAG_INTANGIBLE | ACT_FLAG_ON_POLE | ACT_FLAG_HANGING | ACT_FLAG_RIDING_SHELL)) != 0) continue;
        if ((b->action & ACT_GROUP_MASK) == ACT_GROUP_CUTSCENE || (b->action & ACT_GROUP_MASK) == ACT_GROUP_AUTOMATIC) continue;
        if (b->floor->object != NULL || b->pos[1] - b->floorHeight > 10.0f) continue;
        if (b->floor->type == SURFACE_BURNING || b->floor->type == SURFACE_DEATH_PLANE || b->floor->type == SURFACE_VERTICAL_WIND
            || b->floor->type == SURFACE_INSTANT_QUICKSAND || b->floor->type == SURFACE_DEEP_QUICKSAND) continue;
        buddy = i;
    }
    struct SpawnInfo *s = &gPlayerSpawnInfos[p];
    if (buddy >= 0) {
        vec3f_to_vec3s(s->startPos, gMarioStates[buddy].pos);
        vec3s_set(s->startAngle, 0, gMarioStates[buddy].faceAngle[1], 0);
    } else {
        vec3s_copy(s->startPos, gPlayerSpawnInfos[0].startPos);      /* where the level was entered */
        vec3s_copy(s->startAngle, gPlayerSpawnInfos[0].startAngle);
    }
    if (m->heldObj != NULL) mario_drop_held_object(m);
    stop_shell_music();
    init_mario();
    m->health = 0x880;
    m->hurtCounter = 0;
    m->healCounter = 0;
    m->invincTimer = 90;
    m->interactObj = m->usedObj = NULL;
    m->marioObj->header.gfx.node.flags |= GRAPH_RENDER_ACTIVE;
    m->marioObj->header.gfx.node.flags &= ~GRAPH_RENDER_INVISIBLE;
    m->marioObj->oIntangibleTimer = 0;
    vec3f_set(m->marioObj->header.gfx.scale, 1.0f, 1.0f, 1.0f);
    set_mario_action(m, m->action == ACT_WATER_IDLE ? ACT_WATER_IDLE : ACT_IDLE, 0);
    if (gCurrentArea != NULL && gCurrentArea->camera != NULL) {
        struct Object *boss = gSecondCameraFocus;      /* the others are still fighting him */
        reset_camera(gCurrentArea->camera);
        gSecondCameraFocus = boss;
    }
    M.p[p].respawn = 0;
}

void mp_warp_triggered(struct MarioState *m, s32 sameArea) {
    if (!gMpActive) return;
    s32 p = (s32)(m - gMarioStates);
    M.warp_player = (sameArea && p >= 0 && p < MP_MAX) ? p : -1;
    M.trans_player = M.warp_player;
}

s32 mp_warp_single(void) {
    if (!gMpActive) return -1;
    s32 p = M.warp_player;
    M.warp_player = -1;
    return (p >= 0 && M.p[p].in_game && M.p[p].obj != NULL) ? p : -1;
}

/* A player left: their Mario goes, and nothing they held up stays held up. */
static void remove_player(s32 p) {
    struct MarioState *m = &gMarioStates[p];
    s32 others_busy = 0;
    if (!M.p[p].in_game) return;
    fprintf(stderr, "mp: player %d (%s) left at frame %u\n", p + 1, M.p[p].name, M.frame);
    if (M.p[p].obj != NULL && m->marioObj == M.p[p].obj && m->action != ACT_UNINITIALIZED) {
        mp_ctx(p);
        if (m->heldObj != NULL) mario_drop_held_object(m);
        for (s32 i = 0; i < MP_MAX; i++)
            if (i != p && M.p[i].in_game && (gMarioStates[i].action & ACT_GROUP_MASK) == ACT_GROUP_CUTSCENE) others_busy = 1;
        if ((m->action & ACT_GROUP_MASK) == ACT_GROUP_CUTSCENE && !others_busy) clear_time_stop_flags(TIME_STOP_ENABLED | TIME_STOP_MARIO_AND_DOORS);
        if (M.owner == p && gDialogID >= 0) { gDialogID = -1; reset_dialog_render_state(); }
        M.p[p].obj->header.gfx.node.flags &= ~GRAPH_RENDER_ACTIVE;
        obj_mark_for_deletion(M.p[p].obj);
    }
    M.p[p].in_game = 0;
    M.p[p].obj = NULL;
    M.p[p].respawn = 0;
    if (M.trans_player == p) M.trans_player = -1;
    if (M.warp_player == p) M.warp_player = -1;
    M.cur = -1;                                   /* the leaver's platform and room are not worth keeping */
    M.owner = first_in_game();
    mp_ctx(M.owner);
}

/* start of a game frame: who is still here, and what everyone presses */
void mp_fill_controllers(void) {
    u32 f = M.frame;
    memset(&Cheats, 0, sizeof Cheats);
    for (s32 p = 0; p < MP_MAX; p++)
        if (M.p[p].in_game && M.p[p].drop_at >= 0 && (u32) M.p[p].drop_at <= f) remove_player(p);
    if (sCurrPlayMode != PLAY_MODE_PAUSED && gMenuMode == -1 && gDialogID == -1) M.owner = first_in_game();
    if (M.trans_player >= 0 && !gWarpTransition.isActive && sDelayedWarpOp == WARP_OP_NONE && sWarpDest.type == WARP_TYPE_NOT_WARPING) M.trans_player = -1;
    for (s32 p = 0; p < MP_MAX; p++) {
        In in = { 0, 0, 0 };
        if (M.p[p].in_game) in = M.p[p].ring[f % RING];
        mp_controller_apply(&gMpControllers[p], in.b, in.x, in.y);
    }
    mp_rest();
    if (sCurrPlayMode == PLAY_MODE_NORMAL && gCurrentArea != NULL && sDelayedWarpOp == WARP_OP_NONE && sWarpDest.type == WARP_TYPE_NOT_WARPING)
        for (s32 p = 0; p < MP_MAX; p++)
            if (M.p[p].in_game && M.p[p].respawn > 0 && M.p[p].obj != NULL && --M.p[p].respawn == 0) {
                respawn_player(p);
                mp_rest();
            }
}

/* the level script of an online game calls this first */
s32 lvl_mp_begin(UNUSED s16 arg, UNUSED s32 unused) {
    gCurrSaveFileNum = M.file_num;
    gRandomSeed16 = (u16)(M.seed ^ (M.seed >> 16));
    const char *e = getenv("SM64_MP_LEVEL");                /* testing: start somewhere else (the same on every machine!) */
    return e != NULL && atoi(e) > 0 ? atoi(e) : LEVEL_CASTLE_GROUNDS;
}

s32 mp_block_save(void) { return gMpActive && !M.is_host; }

f32 mp_fx_random_float(void) {
    if (!gMpActive) return random_float();
    sFxSeed = sFxSeed * 1664525u + 1013904223u;
    return (f32)(sFxSeed >> 8) / 16777216.0f;
}

u16 mp_fx_random_u16(void) {
    if (!gMpActive) return random_u16();
    sFxSeed = sFxSeed * 1664525u + 1013904223u;
    return (u16)(sFxSeed >> 12);
}

/* ---- drawing ---- */

void mp_render_begin(void) {
    if (!gMpActive) return;
    M.in_render = 1;
    mp_ctx(M.p[M.local].in_game ? M.local : M.owner);
}

void mp_render_end(void) {
    if (!gMpActive) return;
    M.in_render = 0;
    mp_rest();
}

/* While a Mario is drawn, gMarioState is that Mario's (pointers only; nothing of the context is saved or loaded). */
s32 mp_geo_push(struct Object *o) {
    if (!gMpActive) return -1;
    s32 p = mp_player_of(o), prev = (s32)(gMarioState - gMarioStates);
    if (p < 0) return -1;
    gMarioState = &gMarioStates[p];
    gMarioObject = o;
    return prev;
}

void mp_geo_pop(s32 prev) {
    if (prev < 0 || prev >= MP_MAX) return;
    gMarioState = &gMarioStates[prev];
    gMarioObject = M.p[prev].obj;
}

/* A sign or a talking character is read by one player; the others do not get the text box over their picture. */
s32 mp_hide_dialog(void) { return gMpActive && gMenuMode == -1 && gDialogID >= 0 && M.owner != M.local; }
s32 mp_hide_transition(void) { return gMpActive && M.trans_player >= 0 && M.trans_player != M.local; }
s32 mp_single_transition(void) { return gMpActive && M.trans_player >= 0; }

/* A painting ripples when Mario comes near and the camera of a Mario who jumps in looks at it. With several Marios it
 * is the first one standing at a painting, the same on every machine. */
struct Object *mp_painting_mario(void) {
    if (!gMpActive) return gMarioObject;
    for (s32 i = 0; i < MP_MAX; i++) {
        struct MarioState *m = &gMarioStates[i];
        if (M.p[i].in_game && M.p[i].obj != NULL && m->floor != NULL && m->floor->type >= SURFACE_PAINTING_WOBBLE_A6
            && m->floor->type <= SURFACE_PAINTING_WARP_FC) return M.p[i].obj;
    }
    return M.p[first_in_game()].obj != NULL ? M.p[first_in_game()].obj : gMarioObject;
}
s32 mp_skip_render(void) { return M.skip_render; }

/* ------------------------------------------------------------------------------------------------ text and boxes */

static void ui_box(s32 x1, s32 y1, s32 x2, s32 y2, u8 r, u8 g, u8 b) {       /* y from the top */
    gDPPipeSync(gDisplayListHead++);
    gDPSetRenderMode(gDisplayListHead++, G_RM_OPA_SURF, G_RM_OPA_SURF2);
    gDPSetCycleType(gDisplayListHead++, G_CYC_FILL);
    gDPSetFillColor(gDisplayListHead++, (GPACK_RGBA5551(r, g, b, 1) << 16) | GPACK_RGBA5551(r, g, b, 1));
    gDPFillRectangle(gDisplayListHead++, x1, y1, x2 - 1, y2 - 1);
    gDPPipeSync(gDisplayListHead++);
    gDPSetCycleType(gDisplayListHead++, G_CYC_1CYCLE);
}

static void ui_conv(u8 *dst, const char *s, s32 max) {
    s32 n = 0;
    for (; *s && n < max - 1; s++) {
        u8 c = (u8) *s, d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'A' && c <= 'Z') d = c - 'A' + 0x0A;
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 0x24;
        else if (c == '.') d = 0x3F;
        else if (c == ',') d = 0x6F;
        else if (c == '-') d = 0x9F;
        else if (c == '(') d = 0xE1;
        else if (c == ')') d = 0xE3;
        else if (c == '&') d = 0xE5;
        else if (c == ':') d = 0xE6;
        else if (c == '!') d = 0xF2;
        else if (c == '?') d = 0xF4;
        else if (c == '\'') d = 0x3E;
        else d = 0x9E;
        dst[n++] = d;
    }
    dst[n] = 0xFF;
}

/* y from the bottom (the game's text coordinates); align: 0 left, 1 centred on x */
static void ui_text(s32 x, s32 y, const char *s, s32 align, u8 r, u8 g, u8 b) {
    u8 buf[64];
    ui_conv(buf, s, sizeof buf);
    if (align == 1) x = get_str_x_pos_from_center(x, buf, 10.0f);
    gDPSetEnvColor(gDisplayListHead++, 0, 0, 0, 255);
    print_generic_string(x + 1, y - 1, buf);
    gDPSetEnvColor(gDisplayListHead++, r, g, b, 255);
    print_generic_string(x, y, buf);
}

/* ------------------------------------------------------------------------------------------------ process restart */

static void hex_put(char *dst, const u8 *src, s32 n) {
    static const char d[] = "0123456789abcdef";
    for (s32 i = 0; i < n; i++) { dst[2 * i] = d[src[i] >> 4]; dst[2 * i + 1] = d[src[i] & 15]; }
    dst[2 * n] = 0;
}

static s32 hex_get(u8 *dst, const char *src, s32 max) {
    s32 n = 0;
    for (; src[0] && src[1] && n < max; src += 2, n++) {
        unsigned v = 0;
        if (sscanf(src, "%2x", &v) != 1) break;
        dst[n] = (u8) v;
    }
    return n;
}

/* Start the game program again in the same process. match: an online game begins; lobby: back in the lobby, still
 * connected; neither: a plain start. The connection, when there is one, goes along. */
static void mp_reexec(const NetStart *match, s32 lobby) {
    static u8 rx[8192];
    static char rxhex[16400], buf[1024], sethex[2 * NET_MAX_SETTINGS + 1];
    s32 rx_len = 0, fd = -1;
    unsetenv("SM64_MP_MATCH");
    unsetenv("SM64_MP_LOBBY");
    unsetenv("SM64_MP_RX");
    if (match != NULL || lobby) fd = net_detach(rx, sizeof rx, &rx_len);
    if (fd < 0) { net_stop(); match = NULL; lobby = 0; }
    if (match != NULL) {
        const NetLobby *L = net_lobby();
        char names[MP_MAX * (NET_NAME_LEN + 1) + 1] = "";
        for (s32 i = 0; i < L->n && i < MP_MAX; i++) { strcat(names, L->m[i].name); strcat(names, "/"); }
        hex_put(sethex, match->settings, match->settings_len);
        snprintf(buf, sizeof buf, "%d:%u:%d:%d:%d:%s:%s", fd, match->seed, match->players, match->your_player, L->host_slot == L->your_slot, sethex, names);
        setenv("SM64_MP_MATCH", buf, 1);
    } else if (lobby) {
        snprintf(buf, sizeof buf, "%d", fd);
        setenv("SM64_MP_LOBBY", buf, 1);
    }
    if (fd >= 0) { hex_put(rxhex, rx, rx_len); setenv("SM64_MP_RX", rxhex, 1); }
    if (match == NULL) unsetenv("SM64_MP_AUTO");
    if (M.log) fclose(M.log);
    game_deinit();
    DIR *d = opendir("/proc/self/fd");                 /* nothing of the old run stays open but the connection */
    if (d != NULL) {
        struct dirent *e;
        s32 dfd = dirfd(d), fds[256], n = 0;
        while ((e = readdir(d)) != NULL && n < 256) { s32 k = atoi(e->d_name); if (k > 2 && k != fd && k != dfd) fds[n++] = k; }
        closedir(d);
        while (n > 0) close(fds[--n]);
    }
    execv("/proc/self/exe", sArgv);
    perror("mp: cannot restart the game");
    _exit(1);
}

/* ------------------------------------------------------------------------------------------------ pad, bot */

static OSContPad sPad;                                /* the local pad, read once a displayed frame */
static u16 sUiDown, sUiPressed;
static s32 sUiStickY, sUiStickRepeat;

static void read_local_pad(void) {
    osContGetReadData(&sPad);
    u16 b = sPad.button;
    s32 sy = sPad.stick_y > 50 ? 1 : sPad.stick_y < -50 ? -1 : 0;
    if (b & U_CBUTTONS) sy = 1;
    if (b & D_CBUTTONS) sy = -1;
    sUiPressed = b & ~sUiDown;
    sUiDown = b;
    if (sy != 0 && (sy != sUiStickY || ++sUiStickRepeat > 8)) { sUiStickRepeat = 0; sUiPressed |= sy > 0 ? U_JPAD : D_JPAD; }
    if (sy == 0) sUiStickRepeat = 0;
    sUiStickY = sy;
}

static In bot_input(u32 f) {
    static In in;
    sBotState = sBotState * 1103515245u + 12345u + (u32) sBot;
    u32 r = sBotState >> 8;
    if (f % 20 == 0) {
        in.x = (s8)((r & 255) - 128) * 3 / 4;
        in.y = (s8)(((r >> 8) & 255) - 128) * 3 / 4;
        if ((r >> 16 & 7) == 0) in.x = in.y = 0;
    }
    in.b = 0;
    if ((r >> 3 & 15) == 0) in.b |= A_BUTTON;
    if ((r >> 7 & 31) == 0) in.b |= B_BUTTON;
    if ((r >> 12 & 63) == 0) in.b |= Z_TRIG;
    if (f % 6 < 3 && (r >> 18 & 3) == 0) in.b |= A_BUTTON;
    if ((r >> 4 & 255) == 1) in.b |= R_CBUTTONS;
    if ((r >> 4 & 255) == 2) in.b |= U_CBUTTONS;
    if ((r >> 4 & 255) == 3) in.b |= D_CBUTTONS;
    if ((r >> 2 & 4095) == 5) in.b |= START_BUTTON;
    return in;
}

/* ------------------------------------------------------------------------------------------------ lobby screens */

enum { UI_CLOSED, UI_CONNECTING, UI_HOME, UI_LIST, UI_LOBBY, UI_MESSAGE, UI_STARTING, UI_MATCH_MENU, UI_MATCH_OVER, UI_WAIT_RELEASE };

static struct {
    s32 state, sel, back_to;
    char msg[96];
    u64 t_list, t_state;
    s32 ready;
    u64 over_at;
    s32 over_lobby;
} U;

static void ui_set(s32 st) { U.state = st; U.sel = 0; U.t_state = now_ms(); U.t_list = 0; }
static void ui_message(const char *text, s32 back_to) { snprintf(U.msg, sizeof U.msg, "%s", text); U.back_to = back_to; ui_set(UI_MESSAGE); }
static void ui_sound(s32 ok) { play_sound(ok ? SOUND_MENU_CLICK_FILE_SELECT : SOUND_MENU_CHANGE_SELECT, gDefaultSoundArgs); }

static u32 build_id(void) {
    if (sBuildId == 0) {
        const char *e = getenv("SM64_MP_BUILD_ID");
        u32 h = 2166136261u;
        if (e != NULL && *e) h = (u32) strtoul(e, NULL, 0);
        else {
            /* the same program file on every machine: the only way to be sure they all compute the same game */
            FILE *f = fopen("/proc/self/exe", "rb");
            static u8 buf[65536];
            size_t n;
            if (f != NULL) { while ((n = fread(buf, 1, sizeof buf, f)) > 0) h = fnv(h, buf, (s32) n); fclose(f); }
            h = fnv(h, MP_SIM_VERSION, sizeof MP_SIM_VERSION);
        }
        sBuildId = h ? h : 1;
    }
    return sBuildId;
}

static void make_settings(u8 *s, s32 *len) {
    memset(s, 0, NET_MAX_SETTINGS);
    s[0] = SETTINGS_VER;
    s[1] = (u8) gCurrSaveFileNum;
    s[2] = (u8) M.delay;
    memcpy(s + 4, &gSaveBuffer.files[gCurrSaveFileNum - 1][0], sizeof(struct SaveFile));
    *len = 4 + (s32) sizeof(struct SaveFile);
}

void mp_ui_open(void) {
    if (gMpActive) { ui_set(UI_MATCH_MENU); return; }
    if (net_state() == NETC_ONLINE) { ui_set(net_lobby()->valid ? UI_LOBBY : UI_HOME); return; }
    net_start(sServerHost, sServerPort, sName, build_id());
    ui_set(UI_CONNECTING);
}

static void ui_close(void) {
    if (!gMpActive && !net_lobby()->valid) net_stop();
    ui_set(UI_WAIT_RELEASE);
}

static s32 lobby_all_ready(const NetLobby *L) {
    if (L->n < 2) return 0;
    for (s32 i = 0; i < L->n; i++) if (L->m[i].slot != L->host_slot && !L->m[i].ready) return 0;
    return 1;
}

static void ui_update(void) {
    u16 pr = sUiPressed;
    s32 move = (pr & U_JPAD) ? -1 : (pr & D_JPAD) ? 1 : 0, n = 0;
    s32 a = (pr & A_BUTTON) != 0, b = (pr & B_BUTTON) != 0, start = (pr & START_BUTTON) != 0;
    const NetLobby *L = net_lobby();
    u64 now = now_ms();
    char err[96];

    if (U.state == UI_CLOSED) return;
    if (U.state == UI_WAIT_RELEASE) { if (sUiDown == 0) U.state = UI_CLOSED; return; }
    if (U.state == UI_MATCH_OVER) {
        if (now >= U.over_at || a || start) mp_reexec(NULL, U.over_lobby && net_state() == NETC_ONLINE);
        return;
    }
    if (U.state == UI_MATCH_MENU) {
        n = M.is_host ? 3 : 2;
        if (move) { U.sel = (U.sel + move + n) % n; ui_sound(0); }
        if (b || (pr & L_TRIG) || (a && U.sel == 0)) { ui_set(UI_WAIT_RELEASE); return; }
        if (a && U.sel == 1) { net_send_leave(); net_stop(); mp_reexec(NULL, 0); }
        if (a && U.sel == 2) { net_send_end(); ui_set(UI_WAIT_RELEASE); }
        return;
    }
    if (U.state != UI_MESSAGE && net_state() == NETC_ERROR) { ui_message(net_error(), UI_CLOSED); net_stop(); return; }
    if (net_take_server_error(err, sizeof err)) { ui_message(err, U.state == UI_LOBBY ? UI_LOBBY : UI_HOME); return; }

    switch (U.state) {
        case UI_CONNECTING:
            if (net_state() == NETC_ONLINE) ui_set(UI_HOME);
            else if (b) ui_close();
            else if (sAutoMode && now - U.t_state > 15000) ui_close();
            break;
        case UI_HOME:
            if (L->valid) { ui_set(UI_LOBBY); break; }
            if (move) { U.sel = (U.sel + move + 3) % 3; ui_sound(0); }
            if (sAutoMode == 1) { a = 1; U.sel = 0; }
            if (sAutoMode == 2) { a = 1; U.sel = 1; }
            if (b || (a && U.sel == 2)) ui_close();
            else if (a && U.sel == 0) {
                char title[NET_TITLE_LEN + 1];
                u8 s[NET_MAX_SETTINGS];
                s32 len;
                snprintf(title, sizeof title, "%s'S GAME", sName);
                net_send_create(sAutoMode == 1 ? sAutoPlayers : MP_MAX, title);
                make_settings(s, &len);
                net_send_settings(s, len);
                U.ready = 0;
                ui_sound(1);
            } else if (a && U.sel == 1) { ui_set(UI_LIST); ui_sound(1); }
            break;
        case UI_LIST: {
            const NetLobbyInfo *ls = net_lobbies(&n);
            if (L->valid) { U.ready = 0; ui_set(UI_LOBBY); break; }
            if (now - U.t_list > 1500) { net_send_list(); U.t_list = now; }
            if (n > 0 && move) { U.sel = (U.sel + move + n) % n; ui_sound(0); }
            if (U.sel >= n) U.sel = 0;
            if (sAutoMode == 2) for (s32 i = 0; i < n; i++) if (ls[i].state == 0 && ls[i].players < ls[i].max) { U.sel = i; a = 1; }
            if (b) ui_set(UI_HOME);
            else if (a && n > 0 && now - U.t_state > 300) { net_send_join(ls[U.sel].id); ui_sound(1); U.t_state = now; }
            break;
        }
        case UI_LOBBY: {
            NetStart st;
            s32 host = L->valid && L->host_slot == L->your_slot;
            if (net_take_start(&st)) { ui_set(UI_STARTING); mp_reexec(&st, 0); break; }
            if (!L->valid) { ui_set(UI_HOME); break; }
            if (b) { net_send_leave(); ui_set(UI_HOME); break; }
            if (sAutoMode == 2 && !U.ready && now - U.t_state > 500) a = 1;
            if (sAutoMode == 1 && host && L->n >= sAutoPlayers && lobby_all_ready(L) && now - U.t_state > 1500) { start = 1; U.t_state = now; }
            if (!host && a) { U.ready = !U.ready; net_send_ready(U.ready); ui_sound(1); }
            if (host && (start || a)) {
                if (lobby_all_ready(L)) {
                    u8 s[NET_MAX_SETTINGS];
                    s32 len;
                    make_settings(s, &len);                 /* the save file as it is right now */
                    net_send_settings(s, len);
                    net_send_start();
                    ui_sound(1);
                } else ui_sound(0);
            }
            break;
        }
        case UI_MESSAGE:
            if (a || b || start) {
                if (U.back_to == UI_CLOSED || net_state() != NETC_ONLINE) ui_close();
                else ui_set(U.back_to);
            }
            break;
    }
}

static const char *file_letter(s32 n) { static const char *s[] = { "A", "B", "C", "D" }; return s[(n - 1) & 3]; }

static void ui_menu_line(s32 y, const char *s, s32 selected) {
    if (selected) ui_text(160, y, s, 1, 255, 220, 40);
    else ui_text(160, y, s, 1, 255, 255, 255);
}

static void ui_draw(void) {
    const NetLobby *L = net_lobby();
    char line[96];
    s32 n = 0;
    if (U.state == UI_CLOSED || U.state == UI_WAIT_RELEASE) return;
    create_dl_ortho_matrix();
    gDPSetScissor(gDisplayListHead++, G_SC_NON_INTERLACE, 0, 0, SCREEN_WIDTH, SCREEN_HEIGHT);
    ui_box(40, 28, 280, 212, 16, 24, 72);
    ui_box(40, 28, 280, 50, 200, 40, 40);
    gSPDisplayList(gDisplayListHead++, dl_ia_text_begin);
    ui_text(160, 196, "ONLINE PLAY", 1, 255, 255, 255);
    switch (U.state) {
        case UI_CONNECTING:
            snprintf(line, sizeof line, "Connecting to %s", sServerHost);
            ui_text(160, 130, line, 1, 255, 255, 255);
            ui_text(160, 40, "B: Cancel", 1, 200, 200, 200);
            break;
        case UI_HOME:
            ui_menu_line(150, "Host a game", U.sel == 0);
            ui_menu_line(130, "Join a game", U.sel == 1);
            ui_menu_line(110, "Back", U.sel == 2);
            snprintf(line, sizeof line, "You are %s. Hosting uses File %s", sName, file_letter(gCurrSaveFileNum));
            ui_text(160, 70, line, 1, 200, 200, 200);
            ui_text(160, 40, "A: Choose   B: Back", 1, 200, 200, 200);
            break;
        case UI_LIST: {
            const NetLobbyInfo *ls = net_lobbies(&n);
            if (n == 0) ui_text(160, 130, "No games yet. Waiting...", 1, 255, 255, 255);
            for (s32 i = 0; i < n && i < 7; i++) {
                snprintf(line, sizeof line, "%s  %d of %d%s", ls[i].title, ls[i].players, ls[i].max, ls[i].state ? "  playing" : "");
                ui_menu_line(170 - 16 * i, line, U.sel == i);
            }
            ui_text(160, 40, "A: Join   B: Back", 1, 200, 200, 200);
            break;
        }
        case UI_LOBBY: {
            s32 host = L->host_slot == L->your_slot, file = L->settings_len >= 2 ? L->settings[1] : 1, stars = 0;
            if (L->settings_len >= 4 + (s32) sizeof(struct SaveFile)) {
                struct SaveFile sf;
                memcpy(&sf, L->settings + 4, sizeof sf);
                for (s32 c = 0; c < COURSE_COUNT; c++) for (s32 k = 0; k < 7; k++) stars += (sf.courseStars[c] >> k) & 1;
                for (s32 k = 24; k < 32; k++) stars += (sf.flags >> k) & 1;
            }
            snprintf(line, sizeof line, "File %s   %d %s", file_letter(file), stars, stars == 1 ? "star" : "stars");
            ui_text(160, 172, line, 1, 200, 200, 200);
            for (s32 i = 0; i < L->n; i++) {
                s32 is_host = L->m[i].slot == L->host_slot;
                snprintf(line, sizeof line, "%d  %s", i + 1, L->m[i].name);
                ui_text(70, 150 - 18 * i, line, 0, 255, 255, 255);
                if (is_host) ui_text(210, 150 - 18 * i, "Host", 0, 255, 220, 40);
                else if (L->m[i].ready) ui_text(210, 150 - 18 * i, "Ready", 0, 80, 255, 80);
                else ui_text(210, 150 - 18 * i, "...", 0, 200, 200, 200);
            }
            if (host) ui_text(160, 58, L->n < 2 ? "Waiting for players" : lobby_all_ready(L) ? "A: Start the game" : "Waiting until all are ready", 1, 255, 255, 255);
            else ui_text(160, 58, U.ready ? "Waiting for the host to start" : "A: I am ready", 1, 255, 255, 255);
            ui_text(160, 40, "B: Leave", 1, 200, 200, 200);
            break;
        }
        case UI_MESSAGE:
            ui_text(160, 130, U.msg, 1, 255, 255, 255);
            ui_text(160, 40, "A: OK", 1, 200, 200, 200);
            break;
        case UI_STARTING:
            ui_text(160, 130, "Starting...", 1, 255, 255, 255);
            break;
        case UI_MATCH_MENU:
            for (s32 i = 0; i < M.count; i++) {
                snprintf(line, sizeof line, "%d  %s%s", i + 1, M.p[i].name, i == M.local ? " (you)" : "");
                ui_text(70, 172 - 14 * i, line, 0, 255, 255, 255);
                if (!M.p[i].in_game) ui_text(210, 172 - 14 * i, "Left", 0, 200, 200, 200);
            }
            ui_menu_line(104, "Back to the game", U.sel == 0);
            ui_menu_line(88, "Leave the game", U.sel == 1);
            if (M.is_host) ui_menu_line(72, "End the game for everyone", U.sel == 2);
            ui_text(160, 40, "A: Choose   B: Back", 1, 200, 200, 200);
            break;
        case UI_MATCH_OVER:
            ui_text(160, 130, U.msg, 1, 255, 255, 255);
            break;
    }
    gSPDisplayList(gDisplayListHead++, dl_ia_text_end);
}

/* a frame that shows only the online screens (the game underneath is not running) */
static void ui_only_frame(void) {
    mp_ui_frame_begin();
    ui_draw();
    mp_ui_frame_end();
}

/* drawn over the game's picture, at the end of render_game() */
void mp_draw_overlay(void) {
    char line[48];
    if (gMpActive && U.state == UI_CLOSED && gHudDisplay.flags != 0) {
        s32 row = 0;
        create_dl_ortho_matrix();
        gSPDisplayList(gDisplayListHead++, dl_ia_text_begin);
        for (s32 i = 0; i < M.count; i++) {
            if (i == M.local) continue;
            if (M.p[i].in_game) snprintf(line, sizeof line, "%s %d", M.p[i].name, gMarioStates[i].health > 0 ? gMarioStates[i].health >> 8 : 0);
            else snprintf(line, sizeof line, "%s left", M.p[i].name);
            ui_text(GFX_DIMENSIONS_RECT_FROM_LEFT_EDGE(22), 52 + 14 * row++, line, 0, 255, 255, 255);
        }
        if (M.desync) ui_text(160, 100, "OUT OF SYNC", 1, 255, 60, 60);
        gSPDisplayList(gDisplayListHead++, dl_ia_text_end);
    }
    ui_draw();
}

/* ------------------------------------------------------------------------------------------------ the match loop */

static void on_input(int player, const uint8_t *d, int len) {
    if (!gMpActive || player < 0 || player >= MP_MAX || player == M.local || len < 17 || d[0] != 1) return;
    u32 f = (u32) d[1] | ((u32) d[2] << 8) | ((u32) d[3] << 16) | ((u32) d[4] << 24);
    if ((s32) f != M.p[player].last_frame + 1) return;
    In *in = &M.p[player].ring[f % RING];
    in->b = (u16)(d[5] | (d[6] << 8));
    in->x = (s8) d[7];
    in->y = (s8) d[8];
    M.p[player].last_frame = (s32) f;
    u32 hf = (u32) d[9] | ((u32) d[10] << 8) | ((u32) d[11] << 16) | ((u32) d[12] << 24);
    u32 hv = (u32) d[13] | ((u32) d[14] << 8) | ((u32) d[15] << 16) | ((u32) d[16] << 24);
    if (hv != 0) {
        s32 k = (hf / HASH_EVERY) % 8;
        M.p[player].peer_hash[k].frame = hf;
        M.p[player].peer_hash[k].hash = hv;
        if (M.my_hash[(hf / HASH_EVERY) % 64].frame == hf && M.my_hash[(hf / HASH_EVERY) % 64].hash != 0 && M.my_hash[(hf / HASH_EVERY) % 64].hash != hv && !M.desync) {
            M.desync = 1;
            fprintf(stderr, "mp: OUT OF SYNC with player %d at frame %u (mine %08x, theirs %08x)\n", player, hf, M.my_hash[(hf / HASH_EVERY) % 64].hash, hv);
        }
    }
}

static void on_drop(int player) {
    if (!gMpActive || player < 0 || player >= MP_MAX) return;
    if (M.p[player].drop_at < 0) M.p[player].drop_at = M.p[player].last_frame + 1;
}

static void send_local_input(u32 f, In in) {
    u8 d[17];
    d[0] = 1;
    d[1] = (u8) f; d[2] = (u8)(f >> 8); d[3] = (u8)(f >> 16); d[4] = (u8)(f >> 24);
    d[5] = (u8) in.b; d[6] = (u8)(in.b >> 8); d[7] = (u8) in.x; d[8] = (u8) in.y;
    d[9] = (u8) M.hash_frame; d[10] = (u8)(M.hash_frame >> 8); d[11] = (u8)(M.hash_frame >> 16); d[12] = (u8)(M.hash_frame >> 24);
    d[13] = (u8) M.hash_value; d[14] = (u8)(M.hash_value >> 8); d[15] = (u8)(M.hash_value >> 16); d[16] = (u8)(M.hash_value >> 24);
    net_send_input(d, sizeof d);
    M.p[M.local].ring[f % RING] = in;
    M.p[M.local].last_frame = (s32) f;
}

static s32 frame_ready(u32 f, s32 *waiting_for) {
    for (s32 p = 0; p < MP_MAX; p++) {
        if (!M.p[p].in_game) continue;
        if (M.p[p].drop_at >= 0 && (u32) M.p[p].drop_at <= f) continue;
        if (M.p[p].last_frame < (s32) f) { if (waiting_for) *waiting_for = p; return 0; }
    }
    return 1;
}

static s32 sFinished;
void mp_game_finished(void) { sFinished = 1; }

static void match_over(const char *text, s32 to_lobby) {
    fprintf(stderr, "mp: %s (frame %u)\n", text, M.frame);
    snprintf(U.msg, sizeof U.msg, "%s", text);
    ui_set(UI_MATCH_OVER);
    U.over_at = now_ms() + 3000;
    U.over_lobby = to_lobby;
}

static void match_frame(void) {
    In in = { 0, 0, 0 };
    s32 steps = 0, waiting = -1, lead = 1 << 30;
    u64 now = now_ms();

    net_pump();
    read_local_pad();
    if (U.state == UI_MATCH_OVER) { ui_update(); ui_only_frame(); return; }
    if (net_take_ended()) {
        s32 others = 0;
        for (s32 i = 0; i < M.count; i++) if (i != M.local && M.p[i].in_game && M.p[i].drop_at < 0) others++;
        match_over(M.is_host && others > 0 ? "You ended the game" : others > 0 ? "The host ended the game" : "The other players left", 1);
        return;
    }
    if (net_state() != NETC_ONLINE) { match_over("The connection was lost", 0); return; }
    if (!M.p[M.local].in_game) { match_over("You left the game", 0); return; }
    if (sFinished) {
        if (M.is_host) net_send_end();
        match_over("The game is over", 1);
        return;
    }

    if (U.state == UI_CLOSED && (sUiPressed & L_TRIG)) mp_ui_open();
    else ui_update();
    if (U.state == UI_CLOSED) {
        in.b = sPad.button & ~L_TRIG;
        in.x = sPad.stick_x;
        in.y = sPad.stick_y;
    }

    /* behind the others (their inputs are further ahead than the delay): run more than one frame, draw the last */
    for (s32 p = 0; p < MP_MAX; p++)
        if (p != M.local && M.p[p].in_game && M.p[p].drop_at < 0 && M.p[p].last_frame - (s32) M.frame < lead) lead = M.p[p].last_frame - (s32) M.frame;
    s32 want = 1 + ((lead != 1 << 30 && lead > M.delay) ? (lead - M.delay > 3 ? 3 : lead - M.delay) : 0);

    while (steps < want) {
        while (M.p[M.local].last_frame < (s32)(M.frame + (u32) M.delay)) {
            u32 f = (u32)(M.p[M.local].last_frame + 1);
            send_local_input(f, sBot >= 0 ? bot_input(f) : in);
        }
        if (!frame_ready(M.frame, &waiting)) break;
        M.skip_render = steps + 1 < want && frame_ready(M.frame + 1, NULL);
        game_loop_one_iteration();
        hash_frame_end();
        M.frame++;
        steps++;
        if (!M.skip_render) break;
    }
    M.skip_render = 0;
    if (steps > 0) { M.stall_since = 0; return; }

    /* nothing to run: someone's inputs have not arrived */
    if (M.stall_since == 0) M.stall_since = now;
    if (now - M.stall_since < 1000) { pc_redraw_last(); return; }
    mp_ui_frame_begin();
    create_dl_ortho_matrix();
    gSPDisplayList(gDisplayListHead++, dl_ia_text_begin);
    char line[64];
    snprintf(line, sizeof line, "Waiting for %s", waiting >= 0 ? M.p[waiting].name : "the others");
    ui_text(160, 120, line, 1, 255, 255, 255);
    gSPDisplayList(gDisplayListHead++, dl_ia_text_end);
    ui_draw();
    mp_ui_frame_end();
}

void mp_run_frame(void) {
    if (gMpActive) { match_frame(); return; }
    if (U.state == UI_CLOSED) {
        game_loop_one_iteration();
        return;
    }
    /* the online screens are open over the paused game */
    net_pump();
    read_local_pad();
    ui_update();
    if (U.state == UI_CLOSED) { game_loop_one_iteration(); return; }
    ui_only_frame();
}

/* ------------------------------------------------------------------------------------------------ start of the program */

static void begin_match(const char *spec) {
    s32 fd = -1, players = 0, you = 0, host = 0, n;
    unsigned seed = 0;
    static char sethex[2 * NET_MAX_SETTINGS + 1], names[128];
    static u8 rx[8192];
    const char *rxhex = getenv("SM64_MP_RX");
    sethex[0] = names[0] = 0;
    n = sscanf(spec, "%d:%u:%d:%d:%d:%128[^:]:%127[^:]", &fd, &seed, &players, &you, &host, sethex, names);
    if (n < 6 || players < 1 || players > MP_MAX || you < 0 || you >= players) { fprintf(stderr, "mp: bad start data\n"); return; }
    if (net_adopt(fd, rx, rxhex ? hex_get(rx, rxhex, sizeof rx) : 0) != 0) { fprintf(stderr, "mp: the connection did not survive the restart\n"); return; }

    memset(&M, 0, sizeof M);
    M.count = players;
    M.local = you;
    M.is_host = host;
    M.seed = seed;
    M.settings_len = hex_get(M.settings, sethex, sizeof M.settings);
    M.file_num = (M.settings_len >= 2 && M.settings[1] >= 1 && M.settings[1] <= NUM_SAVE_FILES) ? M.settings[1] : 1;
    M.delay = (M.settings_len >= 3 && M.settings[2] >= 1 && M.settings[2] <= 12) ? M.settings[2] : INPUT_DELAY;
    M.cur = -1;
    M.heavy = 0;
    M.warp_player = M.trans_player = -1;
    M.h_mario = M.h_cam = M.h_obj = M.h_glob = 2166136261u;
    char *nm = names;
    for (s32 i = 0; i < MP_MAX; i++) {
        M.p[i].in_game = i < players;
        M.p[i].drop_at = -1;
        M.p[i].last_frame = M.delay - 1;               /* nobody presses anything in the first frames */
        M.p[i].heavy = malloc((size_t)(__stop_mpctx - __start_mpctx) + 1);
        memcpy(M.p[i].heavy, __start_mpctx, (size_t)(__stop_mpctx - __start_mpctx));
        snprintf(M.p[i].name, sizeof M.p[i].name, "PLAYER %d", i + 1);
        if (nm != NULL && *nm) {
            char *e = strchr(nm, '/');
            if (e != NULL) *e = 0;
            if (*nm) snprintf(M.p[i].name, sizeof M.p[i].name, "%s", nm);
            nm = e != NULL ? e + 1 : NULL;
        }
    }
    /* what could make two machines play differently is the same everywhere */
    gCLIOpts.SkipIntro = 1;
    memset(&Cheats, 0, sizeof Cheats);
    gDebugLevelSelect = 0;
    gShowProfiler = 0;
    gShowDebugText = 0;

    static const NetSink sink = { on_input, on_drop };
    net_set_sink(&sink);
    const char *lg = getenv("SM64_MP_LOG");
    if (lg != NULL && *lg) M.log = fopen(lg, "w");
    if ((lg = getenv("SM64_MP_TRACE")) != NULL) sscanf(lg, "%u:%u", &sTrace0, &sTrace1);
    if ((lg = getenv("SM64_MP_TESTSTAR")) != NULL) sTestStar = atoi(lg);
    gMpActive = 1;
    mp_ctx(0);
    fprintf(stderr, "mp: online game, %d players, you are player %d (%s)%s, file %s, delay %d\n", players, you + 1, M.p[you].name, host ? ", host" : "", file_letter(M.file_num), M.delay);
}

/* after the save files were read from disk: the game is played on the host's file */
void mp_install_save(void) {
    if (!gMpActive || M.settings_len < 4 + (s32) sizeof(struct SaveFile)) return;
    memcpy(&gSaveBuffer.files[M.file_num - 1][0], M.settings + 4, sizeof(struct SaveFile));
    memcpy(&gSaveBuffer.files[M.file_num - 1][1], M.settings + 4, sizeof(struct SaveFile));
}

void mp_boot(UNUSED int argc, char **argv) {
    const char *e;
    sArgv = argv;
    if ((e = getenv("SM64_MP_SERVER")) != NULL && *e) {
        snprintf(sServerHostBuf, sizeof sServerHostBuf, "%s", e);
        char *c = strrchr(sServerHostBuf, ':');
        if (c != NULL) { *c = 0; sServerPort = atoi(c + 1); }
        sServerHost = sServerHostBuf;
    }
    if ((e = getenv("SM64_MP_NAME")) != NULL && *e) snprintf(sName, sizeof sName, "%s", e);
    else {
        char host[64] = "";
        gethostname(host, sizeof host - 1);
        snprintf(sName, 13, "%s", host[0] ? host : "PLAYER");
    }
    for (char *c = sName; *c; c++) {
        if (*c >= 'a' && *c <= 'z') *c -= 32;
        else if (!((*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '-')) *c = ' ';
    }
    if ((e = getenv("SM64_MP_BOT")) != NULL && *e) { sBot = atoi(e); sBotState = (u32) sBot * 2654435761u + 1; }
    M.delay = INPUT_DELAY;
    if ((e = getenv("SM64_MP_DELAY")) != NULL && atoi(e) >= 1 && atoi(e) <= 12) M.delay = atoi(e);

    if ((e = getenv("SM64_MP_MATCH")) != NULL && *e) { begin_match(e); return; }
    if ((e = getenv("SM64_MP_LOBBY")) != NULL && *e) {
        static u8 rx[8192];
        const char *rxhex = getenv("SM64_MP_RX");
        if (net_adopt(atoi(e), rx, rxhex ? hex_get(rx, rxhex, sizeof rx) : 0) == 0) {
            net_send_ready(0);                         /* makes the server tell us the lobby again */
            ui_set(UI_HOME);
        }
        return;
    }
    if ((e = getenv("SM64_MP_AUTO")) != NULL && *e) {
        sAutoMode = e[0] == 'h' ? 1 : 2;
        if (strchr(e, ':') != NULL) sAutoPlayers = atoi(strchr(e, ':') + 1);
        if (sAutoPlayers < 2 || sAutoPlayers > MP_MAX) sAutoPlayers = 2;
        mp_ui_open();
    }
}

#else   /* no online play on this platform: the game is the plain one */

void game_loop_one_iteration(void);
s32 gMpActive = 0;
struct Controller gMpControllers[MP_MAX];
struct MarioBodyState gMpBodyStates[MP_MAX];
u8 __start_mpctx[1], __stop_mpctx[1];
void mp_boot(int argc, char **argv) { (void) argc; (void) argv; }
void mp_run_frame(void) { game_loop_one_iteration(); }
s32 mp_skip_render(void) { return 0; }
void mp_fill_controllers(void) {}
void mp_install_save(void) {}
void mp_game_finished(void) {}
s32 lvl_mp_begin(s16 a, s32 b) { (void) a; (void) b; return LEVEL_CASTLE_GROUNDS; }
s32 mp_first(void) { return 0; }
s32 mp_next(s32 i) { (void) i; return -1; }
s32 mp_cur(void) { return 0; }
s32 mp_player_of(struct Object *o) { return o != NULL && o == gMarioObject ? 0 : -1; }
struct MarioState *mp_state_of(struct Object *o) { (void) o; return gMarioState; }
void mp_share(struct MarioState *m) { (void) m; }
void mp_lose_life(struct MarioState *m) { m->numLives--; }
void mp_obj_begin(struct Object *o) { (void) o; }
void mp_obj_end(void) {}
void mp_objects_done(void) {}
void mp_after_mario_update(void) {}
void mp_on_player_spawned(struct SpawnInfo *i, struct Object *o) { (void) i; (void) o; }
struct SpawnInfo *mp_prepare_spawn_infos(void) { return gMarioSpawnInfo; }
void mp_on_area_loaded(void) {}
void mp_on_objects_cleared(void) {}
void mp_on_init_mario(void) {}
void mp_platform_displacement(s32 apply) { if (apply) apply_mario_platform_displacement(); else update_mario_platform(); }
void mp_update_cameras(void) { if (gCurrentArea != NULL && gCurrentArea->camera != NULL) update_camera(gCurrentArea->camera); }
void mp_camera_flags_all(s32 set, s32 clear) { gCameraMovementFlags |= set; gCameraMovementFlags &= ~clear; }
void mp_regroup(void) {}
s32 mp_player_died(struct MarioState *m, s32 op) { (void) m; (void) op; return -1; }
void mp_warp_triggered(struct MarioState *m, s32 s) { (void) m; (void) s; }
s32 mp_warp_single(void) { return -1; }
void mp_set_owner_cur(void) {}
void mp_merge_controllers(void) {}
void mp_render_begin(void) {}
void mp_render_end(void) {}
s32 mp_geo_push(struct Object *o) { (void) o; return -1; }
void mp_geo_pop(s32 p) { (void) p; }
s32 mp_hide_dialog(void) { return 0; }
s32 mp_hide_transition(void) { return 0; }
s32 mp_single_transition(void) { return 0; }
struct Object *mp_painting_mario(void) { return gMarioObject; }
void mp_draw_overlay(void) {}
void mp_ui_open(void) {}
s32 mp_block_save(void) { return 0; }
f32 mp_fx_random_float(void) { return random_float(); }
u16 mp_fx_random_u16(void) { return random_u16(); }

#endif
