/* controller_pg.c - pi-games bridge for sm64ex on the easel (Raspberry Pi Zero 2 W + touch frame).
 *
 * Added to sm64ex by SM64pi's build (pi/apply.sh); not part of sm64ex. It replaces the stock SDL pad reader and makes the
 * game behave like the other programs the pi-games menu starts:
 *   - every connected controller plays (USB or Bluetooth, hot-plugged, also pads SDL has no mapping for);
 *   - the pi-games web remote works: its on-screen controller, its "Exit game" button and its picture of the screen
 *     (same private pipe as sdk/pg_remote.c in pi-games: /dev/shm/pg-remote-<uid>/in, info, frame.bmp);
 *   - leaving: hold both top corners of the touch screen for 2 s, or Start + Back on a controller for 2 s;
 *   - optional lower render resolution, stretched to the screen ($PG_SM64_RES, see "render scale" below).
 * Fixed layout: A = A, X or B = B, LT / LB = Z, RT / RB = R, right stick and d-pad = C buttons, Start = Start.
 */
#ifdef CAPI_SDL2

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <SDL2/SDL.h>
#ifdef USE_GLES
#include <SDL2/SDL_opengles2.h>
#else
#include <SDL2/SDL_opengl.h>
#endif

#include <ultra64.h>

#include "controller_api.h"
#include "../configfile.h"
#include "../pc_main.h"

#define VK_BASE_PG 0x3000
#define MAX_PADS 4
#define HOLD_MS 2000              /* corners, or Start + Back, held this long: leave */
#define CORNER_X 0.12f            /* each top corner: this share of the width ... */
#define CORNER_Y 0.20f            /* ... and of the height (generous: no touch calibration here) */

/* ------------------------------------------------------------------------------------------------ touch points */
#define MAX_PTS 32
typedef struct { bool on; int64_t id; float x, y; } Pt;
static Pt pts[MAX_PTS];

static void pt_set(int64_t id, bool on, float x, float y) {
    int free_i = -1;
    for (int i = 0; i < MAX_PTS; i++) {
        if (pts[i].on && pts[i].id == id) { if (on) { pts[i].x = x; pts[i].y = y; } else pts[i].on = false; return; }
        if (!pts[i].on && free_i < 0) free_i = i;
    }
    if (on && free_i >= 0) pts[free_i] = (Pt){ true, id, x, y };
}

/* SDL finger events, forwarded by gfx_sdl2.c */
void pg_bridge_finger(int down, int64_t id, float x, float y) { pt_set(id, down != 0, x, y); }

/* ------------------------------------------------------------------------------------------------ evdev fallback
 * SDL's KMSDRM backend usually delivers the touch frame as finger events. When it reports no touch device, read the
 * multitouch (protocol B) or single-touch nodes in /dev/input directly. Only used for the corner hold. */
#define EV_DEVS 4
#define EV_SLOTS 16
typedef struct { int fd, cur, minx, maxx, miny, maxy; bool mt; struct { bool on; float x, y; } s[EV_SLOTS]; } EvDev;
static EvDev evd[EV_DEVS];
static int n_evd;
static bool ev_on;

static bool ev_bit(const unsigned long *a, int b) { return (a[b / (int)(8 * sizeof(long))] >> (b % (int)(8 * sizeof(long)))) & 1; }
static float ev_norm(int v, int lo, int hi) { float n = hi > lo ? (float)(v - lo) / (float)(hi - lo) : 0.0f; return n < 0 ? 0 : n > 1 ? 1 : n; }

static void ev_scan(void) {
    DIR *d = opendir("/dev/input");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && n_evd < EV_DEVS) {
        if (strncmp(e->d_name, "event", 5)) continue;
        char p[300]; snprintf(p, sizeof p, "/dev/input/%s", e->d_name);
        int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned long ab[(ABS_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = { 0 }, kb[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = { 0 }, pb[1] = { 0 };
        struct input_absinfo ax, ay;
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof ab), ab); ioctl(fd, EVIOCGBIT(EV_KEY, sizeof kb), kb); ioctl(fd, EVIOCGPROP(sizeof pb), pb);
        bool mt = ev_bit(ab, ABS_MT_POSITION_X) && ev_bit(ab, ABS_MT_POSITION_Y);
        bool st = ev_bit(ab, ABS_X) && ev_bit(ab, ABS_Y) && ev_bit(kb, BTN_TOUCH);
        bool direct = (pb[0] >> INPUT_PROP_DIRECT) & 1;
        bool pad = ev_bit(kb, BTN_SOUTH) || ev_bit(kb, BTN_TOOL_FINGER);          /* a gamepad or a laptop touchpad: not the screen */
        if ((!mt && !st) || pad || (!direct && !mt) ||
            ioctl(fd, EVIOCGABS(mt ? ABS_MT_POSITION_X : ABS_X), &ax) != 0 || ioctl(fd, EVIOCGABS(mt ? ABS_MT_POSITION_Y : ABS_Y), &ay) != 0) { close(fd); continue; }
        EvDev *v = &evd[n_evd];
        memset(v, 0, sizeof *v);
        v->fd = fd; v->mt = mt; v->minx = ax.minimum; v->maxx = ax.maximum; v->miny = ay.minimum; v->maxy = ay.maximum;
        printf("pg bridge: reading touch from %s\n", p);
        n_evd++;
    }
    closedir(d);
}

static void ev_poll(void) {
    for (int k = 0; k < n_evd; k++) {
        EvDev *v = &evd[k];
        struct input_event ev[64];
        for (;;) {
            ssize_t r = read(v->fd, ev, sizeof ev);
            if (r < (ssize_t)sizeof ev[0]) break;
            for (int i = 0; i < (int)(r / (ssize_t)sizeof ev[0]); i++) {
                const struct input_event *e = &ev[i];
                if (e->type == EV_ABS) {
                    if (e->code == ABS_MT_SLOT) v->cur = e->value < 0 ? 0 : e->value >= EV_SLOTS ? EV_SLOTS - 1 : e->value;
                    else if (e->code == ABS_MT_TRACKING_ID) v->s[v->cur].on = e->value >= 0;
                    else if (e->code == ABS_MT_POSITION_X) v->s[v->cur].x = ev_norm(e->value, v->minx, v->maxx);
                    else if (e->code == ABS_MT_POSITION_Y) v->s[v->cur].y = ev_norm(e->value, v->miny, v->maxy);
                    else if (!v->mt && e->code == ABS_X) v->s[0].x = ev_norm(e->value, v->minx, v->maxx);
                    else if (!v->mt && e->code == ABS_Y) v->s[0].y = ev_norm(e->value, v->miny, v->maxy);
                } else if (e->type == EV_KEY && e->code == BTN_TOUCH && !v->mt) v->s[0].on = e->value != 0;
            }
        }
    }
}

/* ------------------------------------------------------------------------------------------------ web remote pipe */
static int rfd = -1;
static char rdir[96], rbuf[1024];
static int rbuf_n;
static struct { bool on; float ax[6]; uint32_t held; } rpad;
static bool r_shot, r_quit;
static int r_shot_w = 320;

static void remote_start(void) {
    const char *on = getenv("PG_REMOTE");
    if (!on || on[0] != '1') return;
    char path[160];
    struct stat st;
    snprintf(rdir, sizeof rdir, "/dev/shm/pg-remote-%u", (unsigned)getuid());
    if (mkdir(rdir, 0700) != 0 && errno != EEXIST) return;
    if (stat(rdir, &st) != 0 || st.st_uid != getuid() || !S_ISDIR(st.st_mode)) return;
    snprintf(path, sizeof path, "%s/in", rdir);
    if (mkfifo(path, 0600) != 0 && errno != EEXIST) return;
    rfd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (rfd < 0) return;
    if (fstat(rfd, &st) != 0 || !S_ISFIFO(st.st_mode)) { close(rfd); rfd = -1; return; }
    char junk[256];
    while (read(rfd, junk, sizeof junk) > 0) { }
    snprintf(path, sizeof path, "%s/info", rdir);
    FILE *f = fopen(path, "w");
    if (f) { fprintf(f, "sm64\n"); fclose(f); }
    printf("pg bridge: web remote channel on\n");
}

static void remote_stop(void) {
    if (rfd < 0) return;
    char path[160];
    snprintf(path, sizeof path, "%s/info", rdir); unlink(path);
    snprintf(path, sizeof path, "%s/frame.bmp", rdir); unlink(path);
    close(rfd); rfd = -1;
}

static void remote_line(const char *ln) {
    int a = 0; float x = 0, y = 0;
    if ((ln[0] == 'd' || ln[0] == 'm') && sscanf(ln + 1, "%d %f %f", &a, &x, &y) == 3 && a >= 0 && a < 10) pt_set(1000 + a, true, x / 960.0f, y / 540.0f);
    else if (ln[0] == 'u' && sscanf(ln + 1, "%d", &a) == 1 && a >= 0 && a < 10) pt_set(1000 + a, false, 0, 0);
    else if (ln[0] == 'p') {
        float v[6]; unsigned held = 0;
        if (sscanf(ln + 1, "%d %f %f %f %f %f %f %u", &a, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &held) == 8 && a >= 0 && a < 4) {
            rpad.on = true; rpad.held = held;
            for (int k = 0; k < 6; k++) rpad.ax[k] = v[k] < -1 ? -1 : v[k] > 1 ? 1 : v[k];
        }
    } else if (ln[0] == 'P') memset(&rpad, 0, sizeof rpad);
    else if (ln[0] == 'q') r_quit = true;
    else if (ln[0] == 's') {
        int w = 320;
        if (sscanf(ln + 1, "%d", &w) != 1) w = 320;
        r_shot_w = w >= 960 ? 960 : w >= 640 ? 640 : w >= 480 ? 480 : 320;
        r_shot = true;
    }
}

static void remote_poll(void) {
    if (rfd < 0) return;
    for (int guard = 0; guard < 64; guard++) {
        char *nl;
        while ((nl = memchr(rbuf, '\n', (size_t)rbuf_n))) {
            *nl = 0;
            remote_line(rbuf);
            int used = (int)(nl - rbuf) + 1;
            rbuf_n -= used;
            memmove(rbuf, nl + 1, (size_t)rbuf_n);
        }
        if (rbuf_n == (int)sizeof rbuf) rbuf_n = 0;
        ssize_t r = read(rfd, rbuf + rbuf_n, sizeof rbuf - (size_t)rbuf_n);
        if (r <= 0) break;
        rbuf_n += (int)r;
    }
}

static void fit_rect(int w, int h, int ow, int oh, int *x, int *y, int *fw, int *fh);

/* Write the picture the web remote asked for. */
void pg_bridge_frame(int w, int h) {
    static uint8_t *px, *out;
    static int cap_w, cap_h;
    if (!r_shot || rfd < 0 || w < 16 || h < 16 || w > 4096 || h > 4096) return;
    r_shot = false;
    if (w != cap_w || h != cap_h) { free(px); px = malloc((size_t)w * (size_t)h * 4); cap_w = w; cap_h = h; }
    if (!out) out = malloc(960 * 540 * 3);
    if (!px || !out) { cap_w = cap_h = 0; return; }
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);       /* bottom row first, like a BMP */
    if (glGetError() != GL_NO_ERROR) return;
    int ow = r_shot_w, oh = ow * 9 / 16, fx, fy, fw, fh;
    fit_rect(w, h, ow, oh, &fx, &fy, &fw, &fh);                    /* a 4:3 picture keeps its shape inside the 16:9 one */
    if (fw < ow || fh < oh) memset(out, 0, (size_t)ow * (size_t)oh * 3);
    for (int y = 0; y < fh; y++) {
        const uint8_t *row = px + (size_t)(y * h / fh) * (size_t)w * 4;
        uint8_t *o = out + ((size_t)(y + fy) * (size_t)ow + (size_t)fx) * 3;
        for (int x = 0; x < fw; x++) { const uint8_t *s = row + (size_t)(x * w / fw) * 4; o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; o += 3; }
    }
    char tmp[160], path[160];
    snprintf(tmp, sizeof tmp, "%s/frame.tmp", rdir);
    snprintf(path, sizeof path, "%s/frame.bmp", rdir);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    uint32_t size = 54u + (uint32_t)(ow * oh * 3);                  /* all four widths are multiples of 4: rows need no padding */
    uint8_t hd[54] = { 'B', 'M' };
    hd[2] = (uint8_t)size; hd[3] = (uint8_t)(size >> 8); hd[4] = (uint8_t)(size >> 16); hd[5] = (uint8_t)(size >> 24);
    hd[10] = 54; hd[14] = 40;
    hd[18] = (uint8_t)ow; hd[19] = (uint8_t)(ow >> 8); hd[22] = (uint8_t)oh; hd[23] = (uint8_t)(oh >> 8);
    hd[26] = 1; hd[28] = 24;
    fwrite(hd, 1, 54, f);
    fwrite(out, 1, (size_t)(ow * oh * 3), f);
    if (fclose(f) == 0) rename(tmp, path);
}

/* ------------------------------------------------------------------------------------------------ render scale
 * $PG_SM64_RES picks the size the game is drawn at; the picture is then scaled up to the screen.
 *   "320x240", "640x480" ...  an exact size. A shape different from the screen's (4:3 on a 16:9 screen) keeps its shape:
 *                             it is centred with black bars, and the game frames the scene for that shape, as on the N64.
 *   "540", "720" ...          that many lines, as wide as the screen's shape needs (fills the screen).
 * Unset or 0: drawn straight to the screen at its own size. Fewer pixels to fill is the main way to make the game faster
 * on the Zero 2 W. $PG_SM64_FILTER=nearest gives hard pixels instead of a smooth stretch. */
static struct { int state, w, h, win_w, win_h; bool fill; GLuint fbo, tex, depth, prog, vbo; } sc;      /* state: 0 not tried, 1 on, -1 off */

static GLuint sc_shader(GLenum type, const char *src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) { glDeleteShader(sh); return 0; }
    return sh;
}

static void sc_init(int win_w, int win_h) {
    sc.state = -1;
    const char *e = getenv("PG_SM64_RES");
    int w = 0, h = 0;
    bool fill = true;
    if (!e || win_w < 16 || win_h < 16) return;
    if (sscanf(e, "%dx%d", &w, &h) == 2) fill = false;
    else { h = atoi(e); w = (int)((long)win_w * h / win_h + 1) & ~1; }
    if (h < 120 || w < 160 || w > 2048 || h > 2048 || (fill && h >= win_h)) return;
    sc.fill = fill;
    const char *f = getenv("PG_SM64_FILTER");
    GLint filter = (f && f[0] == 'n') ? GL_NEAREST : GL_LINEAR;
    GLint old_tex = 0, old_fbo = 0, old_rb = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &old_tex);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fbo);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &old_rb);
    glGenTextures(1, &sc.tex);
    glBindTexture(GL_TEXTURE_2D, sc.tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    GLenum depth_fmt = GL_DEPTH_COMPONENT16;
#ifdef USE_GLES
    if (ext && strstr(ext, "GL_OES_depth24")) depth_fmt = 0x81A6;      /* GL_DEPTH_COMPONENT24_OES: same precision as the screen's */
#else
    (void)ext; depth_fmt = 0x81A6;
#endif
    glGenRenderbuffers(1, &sc.depth);
    glBindRenderbuffer(GL_RENDERBUFFER, sc.depth);
    glRenderbufferStorage(GL_RENDERBUFFER, depth_fmt, w, h);
    glGenFramebuffers(1, &sc.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, sc.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sc.tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, sc.depth);
    bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    GLuint vs = sc_shader(GL_VERTEX_SHADER, "attribute vec2 p; varying vec2 uv; void main() { uv = p * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }");
    GLuint fs = sc_shader(GL_FRAGMENT_SHADER,
#ifdef USE_GLES
        "precision mediump float;\n"
#endif
        "varying vec2 uv; uniform sampler2D t; void main() { gl_FragColor = vec4(texture2D(t, uv).rgb, 1.0); }");
    if (ok && vs && fs) {
        sc.prog = glCreateProgram();
        glAttachShader(sc.prog, vs); glAttachShader(sc.prog, fs);
        glBindAttribLocation(sc.prog, 0, "p");
        glLinkProgram(sc.prog);
        GLint linked = 0;
        glGetProgramiv(sc.prog, GL_LINK_STATUS, &linked);
        ok = linked != 0;
    } else ok = false;
    if (ok) {
        static const float tri[6] = { -1, -1, 3, -1, -1, 3 };          /* one triangle that covers the screen */
        GLint old_vbo = 0;
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &old_vbo);
        glGenBuffers(1, &sc.vbo);
        glBindBuffer(GL_ARRAY_BUFFER, sc.vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof tri, tri, GL_STATIC_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, (GLuint)old_vbo);
    }
    glBindTexture(GL_TEXTURE_2D, (GLuint)old_tex);
    glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)old_rb);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)old_fbo);
    if (!ok) { printf("pg bridge: render scale not available on this GPU; drawing at %dx%d\n", win_w, win_h); return; }
    sc.w = w; sc.h = h; sc.win_w = win_w; sc.win_h = win_h; sc.state = 1;
    printf("pg bridge: drawing at %dx%d, scaled up to the %dx%d screen (%s, %s)\n", w, h, win_w, win_h, fill ? "fills it" : "keeps its shape", filter == GL_NEAREST ? "nearest" : "smooth");
}

/* where a w x h picture sits inside an ow x oh area when it keeps its shape (centred, bars on two sides) */
static void fit_rect(int w, int h, int ow, int oh, int *x, int *y, int *fw, int *fh) {
    if ((long)w * oh >= (long)h * ow) { *fw = ow; *fh = (int)((long)ow * h / w); }
    else { *fh = oh; *fw = (int)((long)oh * w / h); }
    *x = (ow - *fw) / 2; *y = (oh - *fh) / 2;
}

/* gfx_sdl2.c: the size the game should draw at (the window's own size comes in) */
void pg_scale_dimensions(int *w, int *h) {
    if (sc.state == 0 && SDL_GL_GetCurrentContext()) sc_init(*w, *h);
    if (sc.state == 1) { sc.win_w = *w; sc.win_h = *h; *w = sc.w; *h = sc.h; }
}

/* gfx_sdl2.c, start of a frame: draw into the small picture */
void pg_scale_begin(void) { if (sc.state == 1) glBindFramebuffer(GL_FRAMEBUFFER, sc.fbo); }

/* gfx_sdl2.c, end of a frame: stretch the small picture over the screen, leaving the game's GL state as it was */
void pg_scale_present(void) {
    if (sc.state != 1) return;
    GLint prog = 0, vbo = 0, act = 0, tex = 0, vp[4], a_en = 0, a_size = 4, a_stride = 0, a_type = GL_FLOAT, a_norm = 0, a_buf = 0;
    void *a_ptr = NULL;
    GLint en[8] = { 0 };
    GLboolean scis = glIsEnabled(GL_SCISSOR_TEST), depth = glIsEnabled(GL_DEPTH_TEST), blend = glIsEnabled(GL_BLEND), cull = glIsEnabled(GL_CULL_FACE);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &vbo);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &act);
    glGetIntegerv(GL_VIEWPORT, vp);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &a_en);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_SIZE, &a_size);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &a_stride);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_TYPE, &a_type);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &a_norm);
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &a_buf);
    glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &a_ptr);
    for (int i = 1; i < 8; i++) { glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &en[i]); if (en[i]) glDisableVertexAttribArray((GLuint)i); }
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
    if (sc.fill) glViewport(0, 0, sc.win_w, sc.win_h);
    else {
        int x, y, fw, fh;
        GLfloat cc[4];
        fit_rect(sc.w, sc.h, sc.win_w, sc.win_h, &x, &y, &fw, &fh);
        glGetFloatv(GL_COLOR_CLEAR_VALUE, cc);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);                                  /* the bars */
        glClearColor(cc[0], cc[1], cc[2], cc[3]);
        glViewport(x, y, fw, fh);
    }
    glUseProgram(sc.prog);
    glBindTexture(GL_TEXTURE_2D, sc.tex);
    glBindBuffer(GL_ARRAY_BUFFER, sc.vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (void *)0);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)a_buf);
    if (a_buf || a_ptr) glVertexAttribPointer(0, a_size, (GLenum)a_type, (GLboolean)a_norm, a_stride, a_ptr);
    if (!a_en) glDisableVertexAttribArray(0);
    for (int i = 1; i < 8; i++) if (en[i]) glEnableVertexAttribArray((GLuint)i);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)vbo);
    glBindTexture(GL_TEXTURE_2D, (GLuint)tex);
    glActiveTexture((GLenum)act);
    glUseProgram((GLuint)prog);
    glViewport(vp[0], vp[1], vp[2], vp[3]);
    if (scis) glEnable(GL_SCISSOR_TEST);
    if (depth) glEnable(GL_DEPTH_TEST);
    if (blend) glEnable(GL_BLEND);
    if (cull) glEnable(GL_CULL_FACE);
}

/* gfx_sdl2.c, just before the buffers are swapped (win_w x win_h: the window's drawable size) */
void pg_bridge_swap(int win_w, int win_h) {
    static int after = -1;                 /* $PG_SM64_SHOT_SCREEN=1 (testing): the web picture shows the stretched screen */
    if (after < 0) { const char *e = getenv("PG_SM64_SHOT_SCREEN"); after = e && e[0] == '1'; }
    int w = win_w, h = win_h;
    pg_scale_dimensions(&w, &h);
    if (!after) pg_bridge_frame(w, h);
    pg_scale_present();
    if (after) pg_bridge_frame(win_w, win_h);
}

/* ------------------------------------------------------------------------------------------------ controllers */
static SDL_GameController *gcs[MAX_PADS];
static SDL_JoystickID rejected[16];
static int n_rejected;
static uint32_t next_scan, leave_pad_since, leave_touch_since;
static bool init_ok;

static bool has_ci(const char *h, const char *n) { size_t l = strlen(n); for (; *h; h++) if (!strncasecmp(h, n, l)) return true; return false; }

/* a joystick SDL has no mapping for: the common Linux layouts, by button count (same rule as pi-games' sdk/pg_padinfo.c) */
static bool generic_map(int idx, const char *name) {
    SDL_Joystick *js = SDL_JoystickOpen(idx);
    if (!js) return false;
    int ax = SDL_JoystickNumAxes(js), bt = SDL_JoystickNumButtons(js), ht = SDL_JoystickNumHats(js);
    uint16_t vendor = SDL_JoystickGetVendor(js);
    SDL_JoystickClose(js);
    if (ax < 2 || bt < 4) return false;
    char guid[33], nm[48], map[640];
    SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(idx), guid, sizeof guid);
    size_t k = 0;
    for (const char *p = name; *p && k + 1 < sizeof nm; p++) nm[k++] = (*p == ',' || (unsigned char)*p < 32) ? ' ' : *p;
    nm[k] = 0;
    int n = snprintf(map, sizeof map, "%s,%s,platform:Linux", guid, nm);
#define ADD(s) n += snprintf(map + n, sizeof map - (size_t)n, "%s", s)
    if (bt >= 15) {
        ADD(",a:b0,b:b1,x:b3,y:b4,leftshoulder:b6,rightshoulder:b7,back:b10,start:b11,guide:b12,leftstick:b13,rightstick:b14");
        if (ax >= 6 && vendor == 0x054c) ADD(",leftx:a0,lefty:a1,rightx:a2,righty:a5,lefttrigger:a3,righttrigger:a4");
        else if (ax >= 6) ADD(",leftx:a0,lefty:a1,rightx:a3,righty:a4,lefttrigger:a2,righttrigger:a5");
        else { ADD(",leftx:a0,lefty:a1,lefttrigger:b8,righttrigger:b9"); if (ax >= 4) ADD(",rightx:a2,righty:a3"); }
    } else {
        ADD(",a:b0,b:b1,x:b2,y:b3");
        if (bt >= 6) ADD(",leftshoulder:b4,rightshoulder:b5");
        if (bt >= 8) ADD(",back:b6,start:b7");
        if (bt >= 9) ADD(",guide:b8");
        if (bt >= 11) ADD(",leftstick:b9,rightstick:b10");
        ADD(",leftx:a0,lefty:a1");
        if (ax >= 6) ADD(",lefttrigger:a2,rightx:a3,righty:a4,righttrigger:a5");
        else if (ax >= 4) ADD(",rightx:a2,righty:a3");
    }
    if (ht >= 1) ADD(",dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2");
    ADD(",");
#undef ADD
    if (SDL_GameControllerAddMapping(map) < 0) return false;
    printf("pg bridge: '%s' is not in SDL's controller database: generic mapping (%d axes, %d buttons, %d hats)\n", name, ax, bt, ht);
    return SDL_IsGameController(idx) == SDL_TRUE;
}

static void pads_scan(void) {
    for (int i = 0; i < MAX_PADS; i++)
        if (gcs[i] && !SDL_GameControllerGetAttached(gcs[i])) { printf("pg bridge: controller %d disconnected\n", i); SDL_GameControllerClose(gcs[i]); gcs[i] = NULL; }
    int n = SDL_NumJoysticks();
    for (int idx = 0; idx < n; idx++) {
        SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(idx);
        bool known = id < 0;
        for (int i = 0; i < MAX_PADS && !known; i++) if (gcs[i] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(gcs[i])) == id) known = true;
        for (int i = 0; i < n_rejected && !known; i++) if (rejected[i] == id) known = true;
        if (known) continue;
        const char *nm = SDL_JoystickNameForIndex(idx);
        char name[64]; snprintf(name, sizeof name, "%s", nm && nm[0] ? nm : "Controller");
        bool bad = has_ci(name, "touch") || has_ci(name, "motion sensor") || has_ci(name, "accelerometer") || has_ci(name, "gyro") || has_ci(name, "digitizer");
        if (bad || (!SDL_IsGameController(idx) && !generic_map(idx, name))) { if (n_rejected < 16) rejected[n_rejected++] = id; continue; }
        int slot = -1;
        for (int i = 0; i < MAX_PADS; i++) if (!gcs[i]) { slot = i; break; }
        if (slot < 0) break;
        gcs[slot] = SDL_GameControllerOpen(idx);
        if (gcs[slot]) printf("pg bridge: controller %d connected: '%s'\n", slot, name);
        else if (n_rejected < 16) rejected[n_rejected++] = id;
    }
}

static int buf_watch(void *user, SDL_Event *e);

static void controller_pg_init(void) {
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_Init(SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) { fprintf(stderr, "pg bridge: SDL init error: %s\n", SDL_GetError()); return; }
    const char *mp = getenv("SDL_GAMECONTROLLERCONFIG_FILE");
    if (mp && *mp) SDL_GameControllerAddMappingsFromFile(mp);
    SDL_AddEventWatch(buf_watch, NULL);
    remote_start();
    init_ok = true;
}

/* ---- input buffer ----
 * The game reads the pad once per game frame (30 a second, fewer when the Pi is busy). Looking only at what is held at
 * that moment loses a quick tap that starts and ends between two reads, and turns "let go and press again" inside one
 * frame into one long hold; both break timed moves such as the triple jump. SDL reports every press as an event, in
 * order, so each press is remembered until the game has seen it: a tap is shown as held for one read, and a second
 * press is shown as a release for one read and then the press. */
#define TRIG_ON 0.35f
static uint32_t buf_down, buf_redo, buf_prev;
static bool buf_trig[2];

static int buf_watch(void *user, SDL_Event *e) {
    (void)user;
    if (e->type == SDL_CONTROLLERBUTTONDOWN) {
        switch (e->cbutton.button) {
            case SDL_CONTROLLER_BUTTON_A: buf_down |= 1; break;
            case SDL_CONTROLLER_BUTTON_B: buf_down |= 2; break;
            case SDL_CONTROLLER_BUTTON_X: buf_down |= 4; break;
            case SDL_CONTROLLER_BUTTON_Y: buf_down |= 8; break;
            case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: buf_down |= 16; break;
            case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: buf_down |= 32; break;
            case SDL_CONTROLLER_BUTTON_START: buf_down |= 128; break;
            case SDL_CONTROLLER_BUTTON_DPAD_UP: buf_down |= 256; break;
            case SDL_CONTROLLER_BUTTON_DPAD_DOWN: buf_down |= 512; break;
            case SDL_CONTROLLER_BUTTON_DPAD_LEFT: buf_down |= 1024; break;
            case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: buf_down |= 2048; break;
            default: break;
        }
    } else if (e->type == SDL_CONTROLLERAXISMOTION && (e->caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || e->caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)) {
        int k = e->caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT;
        bool on = e->caxis.value / 32767.0f > TRIG_ON;
        if (on && !buf_trig[k]) buf_down |= k ? 32 : 16;          /* a trigger squeezed past the line is a press of Z / R */
        buf_trig[k] = on;
    }
    return 1;
}

/* held: what is down right now. Returns what the game is shown this read. Back (64) is left alone: it only leaves. */
static uint32_t buf_apply(uint32_t held) {
    uint32_t again = buf_down & buf_prev & ~buf_redo;            /* pressed again while the game still thinks it is held */
    uint32_t out = (held | buf_down | buf_redo) & ~again;
    buf_redo = again;                                            /* the new press is shown on the next read */
    buf_down = 0;
    buf_prev = out;
    return out;
}

static inline s8 stick8(float v) { int i = (int)(v * 127.0f); return (s8)(i < -128 ? -128 : i > 127 ? 127 : i); }

static void controller_pg_read(OSContPad *pad) {
    if (!init_ok) return;
    uint32_t now = SDL_GetTicks();
    if (now >= next_scan) {
        next_scan = now + 1000;
        pads_scan();
        if (!ev_on && now > 3000 && SDL_GetNumTouchDevices() == 0) { ev_on = true; ev_scan(); }
    }
    if (ev_on) ev_poll();
    remote_poll();
    SDL_GameControllerUpdate();

    uint32_t held = 0;                 /* pi-games pad bits: A 1, B 2, X 4, Y 8, LB 16, RB 32, Back 64, Start 128, d-pad 256.. */
    float lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0, best = 0;
    static const struct { SDL_GameControllerButton b; uint32_t bit; } map[] = {
        { SDL_CONTROLLER_BUTTON_A, 1 }, { SDL_CONTROLLER_BUTTON_B, 2 }, { SDL_CONTROLLER_BUTTON_X, 4 }, { SDL_CONTROLLER_BUTTON_Y, 8 },
        { SDL_CONTROLLER_BUTTON_LEFTSHOULDER, 16 }, { SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, 32 }, { SDL_CONTROLLER_BUTTON_BACK, 64 },
        { SDL_CONTROLLER_BUTTON_START, 128 }, { SDL_CONTROLLER_BUTTON_DPAD_UP, 256 }, { SDL_CONTROLLER_BUTTON_DPAD_DOWN, 512 },
        { SDL_CONTROLLER_BUTTON_DPAD_LEFT, 1024 }, { SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 2048 },
    };
    for (int i = 0; i < MAX_PADS; i++) {
        SDL_GameController *g = gcs[i];
        if (!g) continue;
        for (size_t k = 0; k < sizeof map / sizeof map[0]; k++) if (SDL_GameControllerGetButton(g, map[k].b)) held |= map[k].bit;
        float x = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_LEFTX) / 32767.0f, y = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_LEFTY) / 32767.0f;
        float m = x * x + y * y;
        if (m > best) { best = m; lx = x; ly = y; }                  /* the pad whose stick is pushed furthest steers */
        float qx = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_RIGHTX) / 32767.0f, qy = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_RIGHTY) / 32767.0f;
        if (qx * qx + qy * qy > rx * rx + ry * ry) { rx = qx; ry = qy; }
        float a = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_TRIGGERLEFT) / 32767.0f, b = SDL_GameControllerGetAxis(g, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) / 32767.0f;
        if (a > lt) lt = a;
        if (b > rt) rt = b;
    }
    if (rpad.on) {
        held |= rpad.held;
        if (rpad.ax[0] * rpad.ax[0] + rpad.ax[1] * rpad.ax[1] > best) { lx = rpad.ax[0]; ly = rpad.ax[1]; }
        if (rpad.ax[2] * rpad.ax[2] + rpad.ax[3] * rpad.ax[3] > rx * rx + ry * ry) { rx = rpad.ax[2]; ry = rpad.ax[3]; }
        if (rpad.ax[4] > lt) lt = rpad.ax[4];
        if (rpad.ax[5] > rt) rt = rpad.ax[5];
    }

    if (lt > TRIG_ON) held |= 16;
    if (rt > TRIG_ON) held |= 32;
    uint32_t real = held;                                        /* leaving looks at what is really held */
    held = buf_apply(held & ~64u) | (held & 64);
    if (held & 1) pad->button |= A_BUTTON;
    if (held & (2 | 4)) pad->button |= B_BUTTON;
    if (held & 16) pad->button |= Z_TRIG;
    if (held & 32) pad->button |= R_TRIG;
    if (held & 64) pad->button |= L_TRIG;                        /* Back/Select: the online play menu */
    if (held & 128) pad->button |= START_BUTTON;
    if ((held & 256) || (held & 8) || ry < -0.5f) pad->button |= U_CBUTTONS;
    if ((held & 512) || ry > 0.5f) pad->button |= D_CBUTTONS;
    if ((held & 1024) || rx < -0.5f) pad->button |= L_CBUTTONS;
    if ((held & 2048) || rx > 0.5f) pad->button |= R_CBUTTONS;
    float dz = (float)(configStickDeadzone * DEADZONE_STEP) / 32767.0f;
    if (lx * lx + ly * ly > dz * dz) { pad->stick_x = stick8(lx); pad->stick_y = stick8(-ly); }
    if (rx * rx + ry * ry > dz * dz) { pad->ext_stick_x = stick8(rx); pad->ext_stick_y = stick8(-ry); }

    /* leaving, the pi-games way */
    bool tl = false, tr = false;
    for (int i = 0; i < MAX_PTS; i++) if (pts[i].on && pts[i].y < CORNER_Y) { if (pts[i].x < CORNER_X) tl = true; if (pts[i].x > 1.0f - CORNER_X) tr = true; }
    for (int k = 0; k < n_evd; k++) for (int s = 0; s < EV_SLOTS; s++) if (evd[k].s[s].on && evd[k].s[s].y < CORNER_Y) { if (evd[k].s[s].x < CORNER_X) tl = true; if (evd[k].s[s].x > 1.0f - CORNER_X) tr = true; }
    if (tl && tr) { if (!leave_touch_since) leave_touch_since = now ? now : 1; } else leave_touch_since = 0;
    if ((real & 192) == 192) { if (!leave_pad_since) leave_pad_since = now ? now : 1; } else leave_pad_since = 0;
    if (r_quit || (leave_touch_since && now - leave_touch_since >= HOLD_MS) || (leave_pad_since && now - leave_pad_since >= HOLD_MS)) {
        printf("pg bridge: leaving\n");
        game_exit();
    }
}

static u32 controller_pg_rawkey(void) { return VK_INVALID; }

static void controller_pg_rumble_play(f32 strength, f32 length) {
    uint16_t s = (uint16_t)(strength * 65535.0f);
    for (int i = 0; i < MAX_PADS; i++) if (gcs[i]) SDL_GameControllerRumble(gcs[i], s, s, (uint32_t)(length * 1000.0f));
}
static void controller_pg_rumble_stop(void) { for (int i = 0; i < MAX_PADS; i++) if (gcs[i]) SDL_GameControllerRumble(gcs[i], 0, 0, 0); }

static void controller_pg_shutdown(void) {
    remote_stop();
    for (int k = 0; k < n_evd; k++) close(evd[k].fd);
    n_evd = 0;
    for (int i = 0; i < MAX_PADS; i++) if (gcs[i]) { SDL_GameControllerClose(gcs[i]); gcs[i] = NULL; }
    init_ok = false;
}

struct ControllerAPI controller_pg = {
    VK_BASE_PG,
    controller_pg_init,
    controller_pg_read,
    controller_pg_rawkey,
    controller_pg_rumble_play,
    controller_pg_rumble_stop,
    NULL,
    controller_pg_shutdown
};

#endif
