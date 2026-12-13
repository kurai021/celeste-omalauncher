#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "celeste.h"
#include "font_data.h"
#include "gfx_data.h"
#include "tilemap.h"

#define SCREEN_W 128
#define SCREEN_H 128
#define GRID 128
#define FRAME_NS 33333333L
#define MIN_HOLD_MS 120
#define MAX_HOLD_MS 600

#define RUN_DIR "/root/.cache/celeste-owl"
#define FRAME_PATH RUN_DIR "/frame.txt"
#define FRAME_TMP RUN_DIR "/frame.txt.tmp"
#define INPUT_PATH RUN_DIR "/input"
#define AUDIO_DIR "/root/.local/share/celeste-owl/audio"

static unsigned char framebuffer[SCREEN_W * SCREEN_H];
static unsigned char palette_map[16];
static int camera_x, camera_y;
static unsigned int held_buttons;
static int mask_mode;
static long long press_ms[6];
static long long release_ms[6];
static off_t input_offset;
static int paused;
static volatile sig_atomic_t stop_requested;
static unsigned long long frame_counter;
static pid_t music_pid;
static int current_music = -1;
typedef struct {
    int w, h, bpp, pitch;
    const unsigned char *bits;
} bitmap_t;

static bitmap_t gfx_bitmap, font_bitmap;

static uint32_t read_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t read_le16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* Both embedded images are uncompressed, bottom-up 4bpp/1bpp DIBs with
 * 4-byte-aligned rows. Their BMP palettes are unused: the indices are
 * PICO-8 color indices, which the reference renderer remaps with pal(). */
static int bitmap_init(bitmap_t *out, const unsigned char *bytes, size_t len)
{
    uint32_t offset, header_size, compression;
    int w, h, bpp, pitch;

    if (len < 54 || bytes[0] != 'B' || bytes[1] != 'M')
        return -1;
    offset = read_le32(bytes + 10);
    header_size = read_le32(bytes + 14);
    w = (int)read_le32(bytes + 18);
    h = (int)read_le32(bytes + 22);
    bpp = read_le16(bytes + 28);
    compression = read_le32(bytes + 30);

    if (header_size < 40 || offset >= len || w <= 0 || h <= 0 ||
        compression != 0 || (bpp != 4 && bpp != 1))
        return -1;

    pitch = ((w * bpp + 31) / 32) * 4;
    if ((size_t)offset + (size_t)pitch * (size_t)h > len)
        return -1;

    out->w = w;
    out->h = h;
    out->bpp = bpp;
    out->pitch = pitch;
    out->bits = bytes + offset;
    return 0;
}

static unsigned bitmap_pixel(const bitmap_t *bmp, int x, int y)
{
    const unsigned char *row;
    unsigned value;

    if (!bmp || x < 0 || y < 0 || x >= bmp->w || y >= bmp->h)
        return 0;
    row = bmp->bits + (size_t)(bmp->h - 1 - y) * (size_t)bmp->pitch;
    if (bmp->bpp == 4) {
        value = row[x >> 1];
        return (x & 1) ? (value & 0x0f) : (value >> 4);
    }
    value = row[x >> 3];
    return (value >> (7 - (x & 7))) & 1;
}

static int color_index(int col)
{
    int i = col % 16;
    return i < 0 ? i + 16 : i;
}

static unsigned char getcolor(int col)
{
    return palette_map[color_index(col)];
}

static void reset_palette(void)
{
    for (int i = 0; i < 16; i++)
        palette_map[i] = (unsigned char)i;
}

static void put_pixel(int x, int y, int col)
{
    if (x >= 0 && x < SCREEN_W && y >= 0 && y < SCREEN_H)
        framebuffer[y * SCREEN_W + x] = getcolor(col);
}

static void rectfill(int x0, int y0, int x1, int y1, int col)
{
    unsigned char c;
    int width;

    if (x0 > x1 || y0 > y1)
        return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= SCREEN_W) x1 = SCREEN_W - 1;
    if (y1 >= SCREEN_H) y1 = SCREEN_H - 1;
    if (x0 > x1 || y0 > y1)
        return;

    c = getcolor(col);
    width = x1 - x0 + 1;
    for (int y = y0; y <= y1; y++)
        memset(framebuffer + y * SCREEN_W + x0, c, (size_t)width);
}

/* 8x8 blit with clipping and transparent index 0, as in the SDL reference.
 * A nonzero color overrides the source index, like SDL's blit color argument. */
static void blit8(const bitmap_t *bmp, int sx, int sy, int dx, int dy,
                  int flipx, int flipy, int color_override)
{
    if (!bmp)
        return;
    for (int py = 0; py < 8; py++) {
        for (int px = 0; px < 8; px++) {
            unsigned src = bitmap_pixel(bmp,
                                        sx + (flipx ? 7 - px : px),
                                        sy + (flipy ? 7 - py : py));
            if (src == 0)
                continue;
            put_pixel(dx + px, dy + py, color_override ? color_override : (int)src);
        }
    }
}

static void print_string(const char *str, int x, int y, int col)
{
    int c = color_index(col);

    for (; str && *str; str++) {
        unsigned char ch = (unsigned char)*str & 0x7f;
        blit8(&font_bitmap, 8 * (ch % 16), 8 * (ch / 16), x, y, 0, 0, c);
        x += 4;
    }
}

static void draw_line(int x0, int y0, int x1, int y1, int col)
{
    int dx = abs(x1 - x0), dy = abs(y1 - y0);
    int sx, sy, err;

    if (!dx && !dy)
        return;
    sx = x0 < x1 ? 1 : -1;
    sy = y0 < y1 ? 1 : -1;
    err = dx - dy;

    if (!dx) {
        for (; y0 != y1; y0 += sy)
            put_pixel(x0, y0, col);
        return;
    }
    if (!dy) {
        for (; x0 != x1; x0 += sx)
            put_pixel(x0, y0, col);
        return;
    }

    while (x0 != x1 || y0 != y1) {
        int e2;
        put_pixel(x0, y0, col);
        e2 = 2 * err;
        if (e2 > -dy) {
            err -= dy;
            x0 += sx;
        }
        if (e2 < dx) {
            err += dx;
            y0 += sy;
        }
    }
}

static void circfill(int cx, int cy, int r, int col)
{
    int x, y, f, dfx, dfy;

    if (r < 0)
        return;
    if (r <= 1) {
        rectfill(cx - 1, cy, cx + 1, cy, col);
        rectfill(cx, cy - 1, cx, cy + 1, col);
        return;
    }
    if (r <= 2) {
        rectfill(cx - 2, cy - 1, cx + 2, cy + 1, col);
        rectfill(cx - 1, cy - 2, cx + 1, cy + 2, col);
        return;
    }
    if (r <= 3) {
        rectfill(cx - 3, cy - 1, cx + 3, cy + 1, col);
        rectfill(cx - 1, cy - 3, cx + 1, cy + 3, col);
        rectfill(cx - 2, cy - 2, cx + 2, cy + 2, col);
        return;
    }

    f = 1 - r;
    dfx = 1;
    dfy = -2 * r;
    x = 0;
    y = r;
    draw_line(cx, cy - y, cx, cy + r, col);
    draw_line(cx + r, cy, cx - r, cy, col);
    while (x < y) {
        if (f >= 0) {
            y--;
            dfy += 2;
            f += dfy;
        }
        x++;
        dfx += 2;
        f += dfx;
        draw_line(cx + x, cy + y, cx - x, cy + y, col);
        draw_line(cx + x, cy - y, cx - x, cy - y, col);
        draw_line(cx + y, cy + x, cx - y, cy + x, col);
        draw_line(cx + y, cy - x, cx - y, cy - x, col);
    }
}

static int gettileflag(int tile, int flag)
{
    return tile >= 0 && (size_t)tile < sizeof(tile_flags) / sizeof(*tile_flags) &&
           (tile_flags[tile] & (1u << flag)) != 0;
}

static int mget(int tx, int ty)
{
    if (tx < 0 || ty < 0 || tx >= 128 || ty >= 128)
        return 0;
    return tilemap_data[tx + ty * 128];
}

static void spawn_audio(const char *path, pid_t *out)
{
    pid_t p = fork();
    if (p < 0)
        return;
    if (p == 0) {
        setpgid(0, 0);
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO)
                close(devnull);
        }
        execlp("paplay", "paplay", "--volume=24000", path, (char *)NULL);
        _exit(127);
    }
    if (out)
        *out = p;
}

static void stop_music(void)
{
    if (music_pid > 0) {
        kill(-music_pid, SIGTERM);
        kill(music_pid, SIGTERM);
        waitpid(music_pid, NULL, WNOHANG);
        music_pid = 0;
    }
    current_music = -1;
}

static void audio_music(int track)
{
    char path[256];

    if (track == current_music)
        return;
    stop_music();
    if (track < 0)
        return;
    snprintf(path, sizeof path, AUDIO_DIR "/mus%d.ogg", track);
    if (access(path, R_OK) == 0) {
        spawn_audio(path, &music_pid);
        current_music = track;
    }
}

static void audio_sfx(int id)
{
    char path[256];

    snprintf(path, sizeof path, AUDIO_DIR "/snd%d.wav", id);
    if (access(path, R_OK) == 0)
        spawn_audio(path, NULL);
}

static void restart_music(void)
{
    char path[256];

    if (current_music < 0)
        return;
    snprintf(path, sizeof path, AUDIO_DIR "/mus%d.ogg", current_music);
    if (access(path, R_OK) == 0)
        spawn_audio(path, &music_pid);
}

static int pico8emu(CELESTE_P8_CALLBACK_TYPE call, ...)
{
    va_list args;
    int ret = 0;

    va_start(args, call);
    switch (call) {
        case CELESTE_P8_MUSIC: {
            int track = va_arg(args, int);
            (void)va_arg(args, int); /* fade */
            (void)va_arg(args, int); /* mask */
            audio_music(track);
            break;
        }
        case CELESTE_P8_SFX:
            audio_sfx(va_arg(args, int));
            break;

        case CELESTE_P8_SPR: {
            int sprite = va_arg(args, int);
            int x = va_arg(args, int);
            int y = va_arg(args, int);
            int cols = va_arg(args, int);
            int rows = va_arg(args, int);
            int flipx = va_arg(args, int);
            int flipy = va_arg(args, int);
            (void)cols;
            (void)rows;
            if (sprite >= 0)
                blit8(&gfx_bitmap, 8 * (sprite % 16), 8 * (sprite / 16),
                      x - camera_x, y - camera_y, flipx, flipy, 0);
            break;
        }

        case CELESTE_P8_BTN: {
            int b = va_arg(args, int);
            ret = (b >= 0 && b < 6 && (held_buttons & (1u << b))) != 0;
            break;
        }

        case CELESTE_P8_PAL: {
            int a = va_arg(args, int);
            int b = va_arg(args, int);
            if (a >= 0 && a < 16 && b >= 0 && b < 16)
                palette_map[a] = (unsigned char)b;
            break;
        }

        case CELESTE_P8_PAL_RESET:
            reset_palette();
            break;

        case CELESTE_P8_CIRCFILL: {
            int x = va_arg(args, int) - camera_x;
            int y = va_arg(args, int) - camera_y;
            int r = va_arg(args, int);
            int col = va_arg(args, int);
            circfill(x, y, r, col);
            break;
        }

        case CELESTE_P8_PRINT: {
            const char *str = va_arg(args, const char *);
            int x = va_arg(args, int) - camera_x;
            int y = va_arg(args, int) - camera_y;
            int col = va_arg(args, int);
            print_string(str, x, y, col);
            break;
        }

        case CELESTE_P8_RECTFILL: {
            int x0 = va_arg(args, int) - camera_x;
            int y0 = va_arg(args, int) - camera_y;
            int x1 = va_arg(args, int) - camera_x;
            int y1 = va_arg(args, int) - camera_y;
            int col = va_arg(args, int);
            rectfill(x0, y0, x1, y1, col);
            break;
        }

        case CELESTE_P8_LINE: {
            int x0 = va_arg(args, int) - camera_x;
            int y0 = va_arg(args, int) - camera_y;
            int x1 = va_arg(args, int) - camera_x;
            int y1 = va_arg(args, int) - camera_y;
            int col = va_arg(args, int);
            draw_line(x0, y0, x1, y1, col);
            break;
        }

        case CELESTE_P8_MGET: {
            int tx = va_arg(args, int);
            int ty = va_arg(args, int);
            ret = mget(tx, ty);
            break;
        }

        case CELESTE_P8_CAMERA:
            camera_x = va_arg(args, int);
            camera_y = va_arg(args, int);
            break;

        case CELESTE_P8_FGET: {
            int tile = va_arg(args, int);
            int flag = va_arg(args, int);
            ret = gettileflag(tile, flag);
            break;
        }

        case CELESTE_P8_MAP: {
            int mx = va_arg(args, int), my = va_arg(args, int);
            int tx = va_arg(args, int), ty = va_arg(args, int);
            int mw = va_arg(args, int), mh = va_arg(args, int);
            int mask = va_arg(args, int);

            for (int x = 0; x < mw; x++) {
                for (int y = 0; y < mh; y++) {
                    int tile = mget(x + mx, y + my);
                    if (mask == 0 ||
                        (mask == 4 && tile >= 0 &&
                         (size_t)tile < sizeof(tile_flags) / sizeof(*tile_flags) &&
                         tile_flags[tile] == 4) ||
                        gettileflag(tile, mask != 4 ? mask - 1 : mask)) {
                        blit8(&gfx_bitmap, 8 * (tile % 16), 8 * (tile / 16),
                              tx + x * 8 - camera_x, ty + y * 8 - camera_y, 0, 0, 0);
                    }
                }
            }
            break;
        }
    }
    va_end(args);
    return ret;
}

static void reset_game(void)
{
    reset_palette();
    camera_x = camera_y = 0;
    Celeste_P8_set_rndseed((unsigned)time(NULL));
    Celeste_P8_init();
}

static void on_signal(int signum)
{
    (void)signum;
    stop_requested = 1;
}

static void setup_runtime(void)
{
    mkdir("/root/.cache", 0777);
    if (mkdir(RUN_DIR, 0777) != 0 && errno != EEXIST)
        fprintf(stderr, "celeste-owl: cannot create %s: %s\n", RUN_DIR, strerror(errno));

    /* Make sure the input path exists before the OWL app opens it, and ignore
       commands left by an earlier run. */
    {
        FILE *f = fopen(INPUT_PATH, "a");
        struct stat st;
        if (f)
            fclose(f);
        input_offset = stat(INPUT_PATH, &st) == 0 ? st.st_size : 0;
    }

}

static long long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void poll_input(void)
{
    char line[256];
    long long t = now_ms();
    FILE *f = fopen(INPUT_PATH, "r");

    if (!f)
        return;
    if (fseeko(f, input_offset, SEEK_SET) != 0) {
        fclose(f);
        return;
    }

    /* A finger tap can be shorter than one rendered frame. Keep each press
       down for at least MIN_HOLD_MS so the game always sees it. */
    if (!mask_mode) {
        for (int i = 0; i < 6; i++) {
            if (release_ms[i] && t >= release_ms[i]) {
                held_buttons &= ~(1u << i);
                release_ms[i] = 0;
            }
        }
    }

    while (fgets(line, sizeof line, f)) {
        char command[32];
        int n;

        if (sscanf(line, "%31s", command) != 1)
            continue;
        if (strcmp(command, "pause") == 0) {
            paused = !paused;
        } else if (strcmp(command, "reset") == 0) {
            reset_game();
        } else if (strcmp(command, "quit") == 0) {
            stop_requested = 1;
            break;
        } else if (command[0] == 'm') {
            int mask;
            if (sscanf(line + 1, "%d", &mask) == 1) {
                mask_mode = 1;
                held_buttons = (unsigned int)mask & 0x3f;
            }
        } else if (!mask_mode && (command[0] == 'd' || command[0] == 'u')) {
            if (sscanf(line + 1, "%d", &n) == 1 && n >= 0 && n < 6) {
                if (command[0] == 'd') {
                    held_buttons |= 1u << n;
                    press_ms[n] = t;
                    /* No release event is required: a press always lets go
                       itself, and repeated presses below extend it. */
                    release_ms[n] = t + MAX_HOLD_MS;
                } else if (press_ms[n] && t - press_ms[n] < MIN_HOLD_MS) {
                    release_ms[n] = press_ms[n] + MIN_HOLD_MS;
                } else {
                    held_buttons &= ~(1u << n);
                    release_ms[n] = 0;
                }
            }
        }
        input_offset = ftello(f);
    }
    fclose(f);
}

static int write_frame_text(void)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char grid[GRID * GRID];
    int totals[16] = {0};
    FILE *fp;
    int bg = 0;

    for (int gy = 0; gy < GRID; gy++) {
        for (int gx = 0; gx < GRID; gx++) {
            int best = framebuffer[gy * SCREEN_W + gx];
            grid[gy * GRID + gx] = (unsigned char)best;
            totals[best]++;
        }
    }
    for (int i = 1; i < 16; i++)
        if (totals[i] > totals[bg])
            bg = i;

    fp = fopen(FRAME_TMP, "w");
    if (!fp)
        return -1;
    fputc(hex[bg], fp);
    fputc(paused ? 'p' : '.', fp);
    fputc('\n', fp);
    for (int gy = 0; gy < GRID; gy++) {
        for (int gx = 0; gx < GRID; gx++) {
            unsigned char c = grid[gy * GRID + gx];
            fputc(c == bg ? '.' : hex[c], fp);
        }
        fputc('\n', fp);
    }
    if (fclose(fp) != 0) {
        unlink(FRAME_TMP);
        return -1;
    }
    return rename(FRAME_TMP, FRAME_PATH);
}

int main(void)
{
    struct timespec deadline;

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    setup_runtime();
    if (bitmap_init(&gfx_bitmap, gfx_bmp, gfx_bmp_len) != 0 ||
        bitmap_init(&font_bitmap, font_bmp, font_bmp_len) != 0) {
        fprintf(stderr, "celeste-owl: invalid embedded bitmap data\n");
        return 1;
    }

    reset_palette();
    Celeste_P8_set_call_func(pico8emu);
    reset_game();

    clock_gettime(CLOCK_MONOTONIC, &deadline);
    while (!stop_requested) {
        struct timespec now;

        poll_input();
        if (stop_requested)
            break;

        {
            int status;
            pid_t done;
            while ((done = waitpid(-1, &status, WNOHANG)) > 0) {
                if (done == music_pid) {
                    music_pid = 0;
                    restart_music();
                }
            }
        }

        if (!paused)
            Celeste_P8_update();
        Celeste_P8_draw();
        if (write_frame_text() != 0)
            fprintf(stderr, "celeste-owl: failed to write frame grid\n");

        printf("%llu\n", ++frame_counter);
        fflush(stdout);

        deadline.tv_nsec += FRAME_NS;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_nsec -= 1000000000L;
            deadline.tv_sec++;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec > deadline.tv_nsec))
            deadline = now;

        /* Poll between frames too, so a tap does not wait up to 33 ms. */
        {
            struct timespec slice = {0, 4000000L};
            while (!stop_requested) {
                clock_gettime(CLOCK_MONOTONIC, &now);
                if (now.tv_sec > deadline.tv_sec ||
                    (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec))
                    break;
                nanosleep(&slice, NULL);
                poll_input();
            }
        }
    }
    stop_music();
    return 0;
}
