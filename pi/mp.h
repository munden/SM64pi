/* mp.h - SM64pi online play: up to four Marios in one lock-step game. See mp.c for how it works.
 * Added to sm64ex by SM64pi's build (pi/apply.sh); the calls into it are in pi/multiplayer.patch. */
#ifndef MP_H
#define MP_H

#include <PR/ultratypes.h>
#include <PR/gbi.h>
#include "types.h"

#define MP_MAX 4

extern s32 gMpActive;                           /* 1 while an online game is running */
extern struct Controller gMpControllers[MP_MAX];
extern struct MarioBodyState gMpBodyStates[MP_MAX];

/* pc_main.c */
void mp_boot(int argc, char **argv);
void mp_run_frame(void);                        /* in place of game_loop_one_iteration() */
s32 mp_skip_render(void);                       /* this game frame is only simulated, not drawn */
void pc_redraw_last(void);                      /* pc_main.c: draw the last display list again */

/* game_init.c */
void mp_fill_controllers(void);                 /* the players' inputs for this frame -> gMpControllers */
void mp_controller_apply(struct Controller *c, u16 buttons, s8 stickX, s8 stickY);
void mp_ui_frame_begin(void);
void mp_ui_frame_end(void);
struct MarioAnimation *mp_mario_animation(s32 player);
s32 lvl_mp_begin(s16 arg, s32 unused);
void mp_install_save(void);                     /* the host's save file, on every machine */
void mp_game_finished(void);                    /* the game ran to its end (credits over) */

/* one player at a time: for (i = mp_first(); i >= 0; i = mp_next(i)) { ...gMarioState is player i... } (never break out) */
s32 mp_first(void);
s32 mp_next(s32 i);
#define MP_FOR_EACH_PLAYER(i) for ((i) = mp_first(); (i) >= 0; (i) = mp_next(i))
s32 mp_cur(void);                               /* the player gMarioState stands for right now */
s32 mp_player_of(struct Object *o);             /* -1: not a player's Mario */
struct MarioState *mp_state_of(struct Object *o);   /* gMarioState when o is no player's Mario */
void mp_share(struct MarioState *from);         /* coins, stars, keys and lives are everyone's */
void mp_lose_life(struct MarioState *m);

/* objects */
void mp_obj_begin(struct Object *o);            /* before an object's behaviour runs */
void mp_obj_end(void);
void mp_objects_done(void);
void mp_after_mario_update(void);
void mp_on_player_spawned(struct SpawnInfo *info, struct Object *o);
struct SpawnInfo *mp_prepare_spawn_infos(void);
void mp_on_area_loaded(void);
void mp_on_objects_cleared(void);
void mp_on_init_mario(void);
void mp_platform_displacement(s32 apply);
void mp_update_cameras(void);
void mp_camera_flags_all(s32 set, s32 clear);
void mp_regroup(void);                          /* bring the others to the current player (area changed under them) */

/* Mario against Mario (interaction.c): a hit stuns for a moment and costs no health */
u32 mp_mario_attack(struct MarioState *a, struct MarioState *b);
void mp_mario_stun(struct MarioState *a, struct MarioState *b, u32 interaction);

/* warps and dying */
s32 mp_player_died(struct MarioState *m, s32 warpOp);   /* -1: not handled here (use the game's own death) */
void mp_warp_triggered(struct MarioState *m, s32 sameArea);
s32 mp_warp_single(void);                       /* the one player a warp inside the area moves, or -1 for everyone */

/* menus, drawing */
void mp_merge_controllers(void);                /* a screen for everyone: the game reads all the players' pads as one */
void mp_set_owner_cur(void);                    /* the current player owns the menu or dialog that just opened */
void mp_render_begin(void);
void mp_render_end(void);
/* Some models move another object while they are drawn (a thrown rock, a held Mario), measured from the camera.
 * Online every player has another camera, so that is done in the game step instead: mp_geo_sim_object() goes
 * through the model once with the camera at the origin, and nothing is moved while drawing. */
extern s32 gMpGeoSim;
#define MP_GEO_WRITES (!gMpActive || gMpGeoSim)
void mp_geo_sim_object(struct Object *o);       /* rendering_graph_node.c */
s32 mp_geo_push(struct Object *o);
void mp_geo_pop(s32 prev);
s32 mp_hide_dialog(void);
s32 mp_hide_transition(void);
s32 mp_single_transition(void);                 /* a warp inside the area is under way: one player's fade, not everyone's */
struct Object *mp_painting_mario(void);         /* the Mario the paintings react to */
void mp_draw_overlay(void);
void mp_ui_open(void);
s32 mp_block_save(void);
f32 mp_fx_random_float(void);
u16 mp_fx_random_u16(void);

#endif
