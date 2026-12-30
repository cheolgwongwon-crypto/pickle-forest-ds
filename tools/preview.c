/*
 * tools/preview.c - host-side screenshot + test harness for PICKLE FOREST DS
 *
 * Builds the exact same game.c / render.c / ui.c / gfx.c that goes into the
 * NDS ROM, drives it with scripted inputs, dumps 256x384 (top+bottom) PPM
 * screenshots and runs automated checks + a long random-input fuzz.
 *
 *   ./preview shots [outdir]   -> 01_title.ppm ... 10_credits.ppm
 *   ./preview checks           -> automated checks (exit 1 on failure)
 *   ./preview fuzz [frames]    -> random input fuzz + invariant checks
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../source/game.h"
#include "../source/clock60.h"

static uint16_t top_fb[SCREEN_W * SCREEN_H];
static uint16_t bot_fb[SCREEN_W * SCREEN_H];
static const char *g_outdir = "shots";
static int g_shot_no = 0;

static int fail_count = 0;
static int check_count = 0;

static uint16_t get16_test(const uint8_t *p);
static void put16_test(uint8_t *p, uint16_t v);
static void put32_test(uint8_t *p, uint32_t v);
static void fix_crc_buf(uint8_t *buf, int size);
static void downgrade_to_v1(const uint8_t *v2, uint8_t *v1);
static uint32_t rng_after(uint32_t x);
static uint32_t find_seed(int lo, int hi);

#define CHECK(cond, msg) do { \
    check_count++; \
    if (!(cond)) { \
        printf("FAIL: %s (line %d)\n", msg, __LINE__); \
        fail_count++; \
    } \
} while (0)

/* ------------------------------------------------------------ frame input */

static uint8_t g_sfx_buf[128];
static int g_sfx_cnt;

static void sfx_clear(void) { g_sfx_cnt = 0; }

static int has_sfx(int id)
{
    int i;
    for (i = 0; i < g_sfx_cnt; i++) if (g_sfx_buf[i] == id) return 1;
    return 0;
}

static void drain_sfx(Game *g)
{
    int i;
    if (g_sfx_cnt > 96) g_sfx_cnt = 0;
    for (i = 0; i < g->sfx_n && g_sfx_cnt < (int)sizeof(g_sfx_buf); i++)
        g_sfx_buf[g_sfx_cnt++] = g->sfx[i];
    g->sfx_n = 0;
}

static void settle_save(Game *g)
{
    if (g->save_request) {
        uint8_t b[SAVE_FILE_SIZE];
        int n = game_export_save(g, b, (int)sizeof(b));
        game_save_done(g, (n == SAVE_FILE_SIZE && g->save_available) ? 1 : 0, g->save_manual);
    }
}

static void step(Game *g, uint16_t down, uint16_t held, int touch, int tdown, int tx, int ty)
{
    GameInput in;
    in.keys_down = down;
    in.keys_held = held;
    in.touch = touch;
    in.touch_down = tdown;
    in.tx = tx;
    in.ty = ty;
    game_update(g, &in);
    settle_save(g);
    drain_sfx(g);
}

static void idle(Game *g, int frames)
{
    int i;
    for (i = 0; i < frames; i++) step(g, 0, 0, 0, 0, 0, 0);
}

static void press_a(Game *g) { step(g, GK_A, GK_A, 0, 0, 0, 0); step(g, 0, 0, 0, 0, 0, 0); }
static void press_b(Game *g) { step(g, GK_B, GK_B, 0, 0, 0, 0); step(g, 0, 0, 0, 0, 0, 0); }

static void tap(Game *g, int x, int y)
{
    step(g, 0, 0, 1, 1, x, y);
    step(g, 0, 0, 0, 0, x, y);
}

static void tap_rect(Game *g, int x, int y, int w, int h)
{
    tap(g, x + w / 2, y + h / 2);
}

/* teleport the player (feet) to a tile centre */
static void tp(Game *g, int tx, int ty)
{
    g->px = tx * 16 + 8;
    g->py = ty * 16 + 12;
    g->cam_x_q8 = g->px << 8;
    g->camera_snap = 1;
}

static void tppx(Game *g, int px, int py)
{
    g->px = px;
    g->py = py;
    g->cam_x_q8 = g->px << 8;
    g->camera_snap = 1;
}

static void tp_npc(Game *g, int c)
{
    int wx, wy, hop;
    npc_pos(g, c, &wx, &wy, &hop);
    g->px = wx;
    g->py = wy;
    g->cam_x_q8 = g->px << 8;
    g->camera_snap = 1;
}

/* advance dialogue through every choice-less page, stopping at a choice or end */
static void dlg_go(Game *g)
{
    int k;
    for (k = 0; k < 120 && g->dlg.active; k++) {
        if (g->dlg.shown >= g->dlg.text_len && g->dlg.nchoice > 0) return;
        step(g, GK_A, GK_A, 0, 0, 0, 0);
    }
}

/* choose a dialogue option by tapping its real button rect */
static int dlg_choose_touch(Game *g, int idx)
{
    int rx, ry, rw, rh;
    if (!g->dlg.active) return 0;
    if (g->dlg.shown < g->dlg.text_len) step(g, GK_A, GK_A, 0, 0, 0, 0);
    if (g->dlg.shown < g->dlg.text_len || g->dlg.nchoice <= idx) return 0;
    dlg_btn_rect(g->dlg.nchoice, idx, &rx, &ry, &rw, &rh);
    tap_rect(g, rx, ry, rw, rh);
    return 1;
}

/* choose a dialogue option with the D-pad + A */
static int dlg_choose_key(Game *g, int idx)
{
    int k;
    if (!g->dlg.active) return 0;
    if (g->dlg.shown < g->dlg.text_len) step(g, GK_A, GK_A, 0, 0, 0, 0);
    if (g->dlg.shown < g->dlg.text_len || idx >= g->dlg.nchoice) return 0;
    g->dlg.sel = 0;
    for (k = 0; k < idx; k++) step(g, GK_DOWN, GK_DOWN, 0, 0, 0, 0);
    press_a(g);
    return 1;
}

/* full arrival cutscene -> rolling-log world (title touch button + choices) */
static void arrival_to_play(Game *g, int name_idx, int town_idx, int color_idx)
{
    int rx, ry, rw, rh;
    game_init(g);
    game_set_save_available(g, 1);
    g->rng = 0x1234567u;
    title_btn_rect(0, &rx, &ry, &rw, &rh);
    tap_rect(g, rx, ry, rw, rh);
    dlg_go(g); dlg_choose_touch(g, name_idx);
    dlg_go(g); dlg_choose_touch(g, town_idx);
    dlg_go(g); dlg_choose_touch(g, color_idx);
    dlg_go(g);          /* welcome page -> finish -> fade */
    idle(g, 45);        /* fade + enter the world */
}

/* talk to an NPC by standing on them and pressing A */
static void talk_to(Game *g, int c)
{
    tp_npc(g, c);
    press_a(g);
}

/* --------------------------------------------------------------- helpers */

static int has_sub(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    if (nl == 0) return 1;
    while (*hay) {
        if (strncmp(hay, needle, nl) == 0) return 1;
        hay++;
    }
    return 0;
}

static int render_nonuniform(const uint16_t *fb)
{
    int i, n = 0;
    uint16_t ref = fb[0];
    for (i = 0; i < SCREEN_W * SCREEN_H; i++) if (fb[i] != ref) n++;
    return n;
}

static int render_diff(const uint16_t *a, const uint16_t *b)
{
    int i, n = 0;
    for (i = 0; i < SCREEN_W * SCREEN_H; i++) if (a[i] != b[i]) n++;
    return n;
}

/* --------------------------------------------------------- ppm / shots */

static void save_ppm_path(const char *path)
{
    FILE *f = fopen(path, "wb");
    int i;
    if (!f) {
        printf("FAIL: cannot write %s\n", path);
        fail_count++;
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", SCREEN_W, SCREEN_H * 2);
    for (i = 0; i < SCREEN_W * SCREEN_H * 2; i++) {
        uint16_t p = i < SCREEN_W * SCREEN_H ? top_fb[i] : bot_fb[i - SCREEN_W * SCREEN_H];
        unsigned char rgb[3];
        rgb[0] = (unsigned char)(((p & 31u) * 255u) / 31u);
        rgb[1] = (unsigned char)((((p >> 5) & 31u) * 255u) / 31u);
        rgb[2] = (unsigned char)((((p >> 10) & 31u) * 255u) / 31u);
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
}

static void shot(const Game *g, const char *name)
{
    char path[512];
    Game clean = *g;
    /* preview screenshots should not be covered by transient banners/toasts */
    if (clean.state == ST_PLAY) { clean.chapter_banner_frames = 0; clean.toast_frames = 0; }
    game_render_top(&clean, top_fb);
    game_render_bottom(&clean, bot_fb);
    g_shot_no++;
    snprintf(path, sizeof(path), "%s/%02d_%s.ppm", g_outdir, g_shot_no, name);
    save_ppm_path(path);
    printf("  shot %s\n", path);
}

/* ======================================================================== */
/*  checks: clock60 + Johab font + text wrap + story audit                  */
/* ======================================================================== */

static void test_clock60(void)
{
    Clock60 c;
    const uint32_t freq = 523655u;
    const uint32_t vb_q8 = clock60_vb_ticks_q8(freq);
    uint64_t now = 1000000ull;
    int i, sum = 0, r;

    clock60_init(&c, now, freq, 4);
    now += vb_q8 / 256;
    r = clock60_step(&c, now);
    CHECK(r == 1, "clock60: one VBlank -> 1 frame");
    now += (vb_q8 / 256) * 3 + 20;
    r = clock60_step(&c, now);
    CHECK(r >= 2 && r <= 4, "clock60: multi-VBlank catch-up");
    now += (uint64_t)freq * 10;
    r = clock60_step(&c, now);
    CHECK(r == 4, "clock60: lid-sleep gap clamps to 4 frames");
    clock60_init(&c, now, freq, 4);
    for (i = 0; i < 600; i++) { now += vb_q8 / 256; sum += clock60_step(&c, now); }
    CHECK(sum == 600, "clock60: 600 VBlanks -> exactly 600 ticks");
}

static void test_font(void)
{
    uint16_t rows[10];
    uint16_t fb[SCREEN_W * 40];
    int cp, ok = 0, nonzero = 0, i, j, painted = 0;
    static const uint32_t jamo_cp[14] = {
        0x3131, 0x3134, 0x3137, 0x3139, 0x3141, 0x3142, 0x3145,
        0x3147, 0x3148, 0x314A, 0x314B, 0x314C, 0x314D, 0x314E
    };
    uint16_t masks[14][10];

    for (cp = 0xAC00; cp <= 0xD7A3; cp++) {
        int y, nz = 0;
        if (gfx_kr_compose((uint32_t)cp, rows)) {
            ok++;
            for (y = 0; y < 10; y++) if (rows[y]) nz++;
            if (nz > 0) nonzero++;
        }
    }
    CHECK(ok == 11172 && nonzero == 11172, "Johab engine composes all 11,172 syllables");
    CHECK(gfx_glyph_exists('A') && gfx_glyph_exists(0xAC00) && gfx_glyph_exists(0x314C) &&
          gfx_glyph_exists(0x00B7) && gfx_glyph_exists(0x2665), "supported glyph set");
    CHECK(!gfx_glyph_exists(0x2605) && !gfx_glyph_exists(0x2192) && !gfx_glyph_exists(0x2026),
          "unsupported glyphs flagged (no tofu)");
    CHECK(gfx_text_width("가나다", 1) == 3 * 11 - 1, "Hangul advance width");
    CHECK(gfx_text_width("AB", 1) == 2 * 6 - 1, "ASCII advance width");

    for (i = 0; i < 14; i++) {
        int nz = 0;
        CHECK(gfx_glyph_exists(jamo_cp[i]) && gfx_jamo_index(jamo_cp[i]) == i, "14 jamo ㄱ..ㅎ supported");
        memset(fb, 0, sizeof(fb));
        gfx_text(fb, 4, 20, cons_glyph[i], 0xFFFFu, 1);
        for (j = 0; j < SCREEN_W * 40; j++) if (fb[j] != 0) { painted++; nz++; }
        CHECK(nz > 15, "jamo glyph paints pixels");
        for (j = 0; j < 10; j++) {
            uint16_t m = 0;
            int xx;
            for (xx = 0; xx < 10; xx++) if (fb[(20 - 3 + j) * SCREEN_W + 4 + xx] != 0) m |= (uint16_t)(1u << xx);
            masks[i][j] = m;
        }
    }
    CHECK(painted > 14 * 15, "all 14 jamo painted");
    {
        int k, distinct = 1;
        for (i = 0; i < 14 && distinct; i++) {
            for (k = i + 1; k < 14; k++) {
                int same = 1, y;
                for (y = 0; y < 10; y++) if (masks[i][y] != masks[k][y]) same = 0;
                if (same) { distinct = 0; break; }
            }
        }
        CHECK(distinct, "all 14 jamo masks are distinct");
    }
    /* fixed ㅌ (U+314C) check: must be the 12th mask and not a broken glyph */
    CHECK(masks[11][0] == 0x3FFu && masks[11][4] == 0x3FFu && masks[11][9] == 0x3FFu, "ㅌ U+314C is the fixed 3-bar mask");
    CHECK(!gfx_glyph_exists(0x3132) && !gfx_glyph_exists(0x3140), "unused compat jamo flagged");
    CHECK(gfx_glyph_exists(0x2665) && gfx_glyph_exists(0x2764), "heart glyphs supported");
    /* gfx_jamo_big paints a scaled mask */
    memset(fb, 0, sizeof(fb));
    gfx_jamo_big(fb, 2, 2, CONS_TIEUT, 2, 0xFFFFu, 0);
    {
        int nz = 0;
        for (i = 0; i < SCREEN_W * 40; i++) if (fb[i] != 0) nz++;
        CHECK(nz > 60, "gfx_jamo_big paints a scaled consonant mask");
    }
    /* v1.1.0: 15th legendary double consonant ㅃ (U+3143, 빠밤이) */
    CHECK(gfx_glyph_exists(0x3143) && gfx_jamo_index(0x3143) == CONS_SSANG && CONS_SSANG == 14,
          "15th consonant ㅃ (U+3143) is glyph index 14");
    {
        uint16_t f3[SCREEN_W * 40];
        int nz = 0, ok2 = 0, y;
        uint16_t m14[10];
        memset(f3, 0, sizeof(f3));
        gfx_text(f3, 4, 20, "ㅃ", 0xFFFFu, 1);
        for (j = 0; j < SCREEN_W * 40; j++) if (f3[j] != 0) nz++;
        CHECK(nz > 15, "ㅃ glyph paints pixels");
        for (y = 0; y < 10; y++) {
            uint16_t mm = 0;
            int xx;
            for (xx = 0; xx < 10; xx++) if (f3[(20 - 3 + y) * SCREEN_W + 4 + xx] != 0) mm |= (uint16_t)(1u << xx);
            m14[y] = mm;
        }
        for (i = 0; i < 14; i++) {
            int same = 1;
            for (y = 0; y < 10; y++) if (masks[i][y] != m14[y]) same = 0;
            if (same) ok2 = 1;
        }
        CHECK(!ok2, "ㅃ mask is distinct from all 14 village consonants");
        CHECK(m14[4] == 0x3CFu && m14[9] == 0x3CFu && m14[0] == 0x249u, "ㅃ is the double-ㅂ mask");
        memset(fb, 0, sizeof(fb));
        gfx_jamo_big(fb, 2, 2, CONS_SSANG, 3, 0xFFFFu, 0);
        nz = 0;
        for (i = 0; i < SCREEN_W * 40; i++) if (fb[i] != 0) nz++;
        CHECK(nz > 100, "gfx_jamo_big paints ㅃ 빠밤이");
    }
}

static void test_text_wrap_and_audit(void)
{
    char lines[4][72];
    int n;
    n = game_text_wrap("짧은 문장", 232, lines, 4);
    CHECK(n == 1 && strcmp(lines[0], "짧은 문장") == 0, "wrap: short line stays one line");
    n = game_text_wrap("가나다라마바사아자차카타파하가나다라마바사아자차카타파하가나다라마바사아자차카타파하", 232, lines, 4);
    CHECK(n >= 2, "wrap: long sentence breaks into multiple lines");
    n = game_text_wrap("", 232, lines, 4);
    CHECK(n == 0, "wrap: empty text -> 0 lines");
    CHECK(game_story_audit() == 0, "story audit: every script line/choice drawable and fits its box");
}

/* ======================================================================== */
/*  checks: title, arrival cutscene, custom picker, pet link owner name     */
/* ======================================================================== */

static void test_title_and_arrival(void)
{
    Game g;
    int rx, ry, rw, rh;
    game_init(&g);
    game_set_save_available(&g, 1);
    g.rng = 0x11112222u;
    CHECK(g.state == ST_TITLE && !g.save_loaded, "boots to the title screen");
    /* continue without save does nothing */
    title_btn_rect(1, &rx, &ry, &rw, &rh);
    tap_rect(&g, rx, ry, rw, rh);
    CHECK(g.state == ST_TITLE, "이어하기 without save stays on title");
    /* new game button starts the arrival cutscene */
    title_btn_rect(0, &rx, &ry, &rw, &rh);
    tap_rect(&g, rx, ry, rw, rh);
    CHECK(g.state == ST_ARRIVAL && g.bot_mode == BOT_DIALOGUE, "새로 시작 -> arrival cutscene");
    CHECK(g.dlg.active && g.dlg.speaker == CONS_TIEUT, "arrival: ㅌ 트래버 speaks");
    CHECK(has_sub(g.dlg.text, "막차"), "arrival line mentions the last forest bus");
    dlg_go(&g);
    CHECK(g.dlg.nchoice == 4, "name question offers 4 choices");
    CHECK(strcmp(g.dlg.choice[0], "권은우") == 0 && strcmp(g.dlg.choice[1], "권팝") == 0 &&
          strcmp(g.dlg.choice[2], "트래버") == 0 && strcmp(g.dlg.choice[3], "직접 입력") == 0,
          "name choices: 권은우 / 권팝 / 트래버 / 직접 입력");
    CHECK(dlg_choose_touch(&g, 0), "pick 권은우 with touch");
    dlg_go(&g);
    CHECK(g.dlg.action == DLG_ARRIVE_TOWN && has_sub(g.dlg.text, "권은우님!"), "town question greets 권은우님");
    CHECK(g.dlg.nchoice == 4, "town question offers 4 choices");
    dlg_choose_touch(&g, 0);   /* 피클의 숲 */
    dlg_go(&g);
    CHECK(g.dlg.action == DLG_ARRIVE_COLOR && g.dlg.nchoice == 4, "color question offers 4 colors");
    CHECK(strcmp(g.dlg.choice[3], "황금 420") == 0, "color choice 황금 420");
    dlg_choose_touch(&g, 1);   /* 하늘 */
    dlg_go(&g);
    CHECK(g.player_name[0] && strcmp(g.player_name, "권은우") == 0 && strcmp(g.town_name, "피클의 숲") == 0,
          "name + town stored");
    CHECK(g.player_color == PC_SKY, "player color 하늘 stored");
    CHECK(has_sub(g.dlg.text, "어서 오세요") || !g.dlg.active, "welcome line shown");
    dlg_go(&g);
    CHECK(g.arrival_fade > 0, "after welcome -> fade into the world");
    idle(&g, 45);
    CHECK(g.state == ST_PLAY && g.bot_mode == BOT_HUD && g.chapter == 1, "arrival ends in the world at Ch.1");
    CHECK(g.px == SPAWN_X && g.py == SPAWN_Y, "player spawns at the village entrance");
    CHECK(has_sub(g.toast, "도착") && has_sub(g.chapter_banner, "제1장"), "arrival toast + Ch.1 banner");
    CHECK(g.wave_frames > 0, "ㅌ 트래버 waves hello after arrival");

    /* keyboard-only path + custom inline picker */
    game_init(&g);
    game_set_save_available(&g, 1);
    g.rng = 0x33334444u;
    step(&g, GK_A, GK_A, 0, 0, 0, 0);   /* title: 새로 시작 */
    dlg_go(&g);
    CHECK(dlg_choose_key(&g, 3), "choose 직접 입력 with D-pad + A");
    CHECK(g.bot_mode == BOT_PICKER && g.picker_for == 0, "custom name opens the inline picker");
    {
        int i, t_star = -1, t_ha = -1;
        for (i = 0; i < 20; i++) {
            const char *lab = picker_tile_label(0, i);
            if (lab && strcmp(lab, "별") == 0) t_star = i;
            if (lab && strcmp(lab, "하") == 0) t_ha = i;
        }
        CHECK(t_star >= 0 && t_ha >= 0, "picker has 별 and 하 tiles");
        picker_tile_rect(t_star, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
        picker_tile_rect(t_ha, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
        CHECK(strcmp(g.picker_buf, "별하") == 0, "picker tiles build 별하");
        picker_ctrl_rect(1, &rx, &ry, &rw, &rh);   /* 완료 */
        tap_rect(&g, rx, ry, rw, rh);
        CHECK(strcmp(g.player_name, "별하") == 0 && g.dlg.active && g.dlg.action == DLG_ARRIVE_TOWN,
              "picker 완료 stores the custom name and asks the town name");
    }
    dlg_go(&g);
    dlg_choose_touch(&g, 3);   /* 직접 입력 for town */
    CHECK(g.bot_mode == BOT_PICKER && g.picker_for == 1, "custom town opens the town picker");
    {
        int i, t_min = -1, t_teu = -1, t_sp = -1, t_sup = -1;
        for (i = 0; i < 20; i++) {
            const char *lab = picker_tile_label(1, i);
            if (lab && strcmp(lab, "민") == 0) t_min = i;
            if (lab && strcmp(lab, "트") == 0) t_teu = i;
            if (lab && strcmp(lab, "빈칸") == 0) t_sp = i;
            if (lab && strcmp(lab, "숲") == 0) t_sup = i;
        }
        picker_tile_rect(t_min, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
        picker_tile_rect(t_teu, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
        picker_tile_rect(t_sp, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
        picker_tile_rect(t_sup, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
        CHECK(strcmp(g.picker_buf, "민트 숲") == 0, "town picker builds 민트 숲");
        /* backspace then type 숲 again */
        picker_ctrl_rect(0, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);   /* 지우기 */
        picker_tile_rect(t_sup, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
        picker_ctrl_rect(1, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);   /* 완료 */
        CHECK(strcmp(g.town_name, "민트 숲") == 0 && g.dlg.active && g.dlg.action == DLG_ARRIVE_COLOR,
              "custom town stored -> color question");
    }
    dlg_go(&g);
    dlg_choose_touch(&g, 3);   /* 황금 420 */
    dlg_go(&g);
    idle(&g, 45);
    CHECK(g.state == ST_PLAY && g.player_color == PC_GOLD && strcmp(g.player_name, "별하") == 0 &&
          strcmp(g.town_name, "민트 숲") == 0, "custom name/town/color arrive in the world");

    /* cancel inside the picker returns to the question */
    game_init(&g);
    game_set_save_available(&g, 1);
    tap_rect(&g, TI_NEW_X, TI_NEW_Y, TI_NEW_W, TI_NEW_H);
    dlg_go(&g);
    dlg_choose_touch(&g, 3);
    CHECK(g.bot_mode == BOT_PICKER, "picker open again");
    press_b(&g);
    CHECK(g.bot_mode == BOT_DIALOGUE && g.dlg.active && g.dlg.action == DLG_ARRIVE_NAME,
          "picker cancel returns to the name question");
    /* empty confirm refused */
    dlg_choose_touch(&g, 3);
    picker_ctrl_rect(1, &rx, &ry, &rw, &rh);
    tap_rect(&g, rx, ry, rw, rh);
    CHECK(g.bot_mode == BOT_PICKER && g.picker_buf[0] == 0, "empty picker name cannot be confirmed");
}

static void test_pet_link(void)
{
    uint8_t buf[PET_SAVE_SIZE];
    FILE *f;
    PetLink info;
    Game g;
    char badge[64];
    int n;

    /* fixture: owner 권은우, secret form 우주 트래버 */
    f = fopen("tools/fixtures/trevor_pet_space.sav", "rb");
    if (!f) f = fopen("../tools/fixtures/trevor_pet_space.sav", "rb");
    CHECK(f != NULL, "pet fixture reads");
    if (!f) return;
    n = (int)fread(buf, 1, sizeof(buf), f);
    fclose(f);
    CHECK(n == PET_SAVE_SIZE, "pet fixture is 336 bytes");
    CHECK(pet_link_parse(buf, n, &info) == 1 && info.linked && info.secret_form == PET_FORM_SPACE, "pet link parses TRVP v3");
    CHECK(strcmp(info.owner, "권은우") == 0 && info.owner_set, "pet owner is 권은우");
    game_init(&g);
    game_link_pet_info(&g, &info);
    game_pet_badge_line(&g, badge);
    CHECK(strcmp(badge, "권은우님 · 우주 트래버") == 0, "pet badge: 권은우님 · 우주 트래버");
    /* the owner name becomes the first arrival choice */
    tap_rect(&g, TI_NEW_X, TI_NEW_Y, TI_NEW_W, TI_NEW_H);
    dlg_go(&g);
    CHECK(strcmp(g.dlg.choice[0], "권은우") == 0 && g.dlg.nchoice == 4, "pet owner name is arrival choice 0");
    /* corrupt CRC rejected */
    buf[20] ^= 0x55;
    CHECK(pet_link_parse(buf, n, &info) == 0 && !info.linked, "pet link rejects corrupted CRC");
    /* wrong size rejected */
    CHECK(pet_link_parse(buf, n - 1, &info) == 0, "pet link rejects wrong size");
    /* cyber form: owner 주인님 -> already ends with 님 */
    f = fopen("tools/fixtures/trevor_pet_cyber.sav", "rb");
    if (!f) f = fopen("../tools/fixtures/trevor_pet_cyber.sav", "rb");
    if (f) {
        n = (int)fread(buf, 1, sizeof(buf), f);
        fclose(f);
        CHECK(pet_link_parse(buf, n, &info) && info.secret_form == PET_FORM_CYBER, "cyber pet parses");
        game_init(&g);
        game_set_save_available(&g, 1);
        game_link_pet_info(&g, &info);
        game_pet_badge_line(&g, badge);
        CHECK(strcmp(badge, "주인님 · 사이버 420") == 0, "owner ending 님 keeps single 님");
        tap_rect(&g, TI_NEW_X, TI_NEW_Y, TI_NEW_W, TI_NEW_H);
        dlg_go(&g);
        CHECK(strcmp(g.dlg.choice[0], "주인") == 0, "owner 님 is stripped for the name choice");
    }
    game_link_pet_info(&g, 0);
    CHECK(!g.pet.linked, "clearing the pet link works");
}

/* ======================================================================== */
/*  checks: movement & collision                                           */
/* ======================================================================== */

static void test_movement(void)
{
    Game g;
    int x0, i;
    arrival_to_play(&g, 0, 0, 0);
    x0 = g.px;
    for (i = 0; i < 30; i++) step(&g, 0, GK_RIGHT, 0, 0, 0, 0);
    CHECK(g.px > x0 + 20, "holding RIGHT walks east (sub-pixel speed)");
    CHECK(g.pdir == 3, "facing right while walking east");
    CHECK(g.cam_x_q8 != 0 || g.px > 128, "camera tracks the player");
    CHECK(g.part_n > 0, "walking spawns tiny footstep dust puffs");
    /* walk left into the pond edge: water must block */
    tp(&g, 9, 13);
    for (i = 0; i < 80; i++) step(&g, 0, GK_LEFT, 0, 0, 0, 0);
    CHECK(g.px >= 9 * 16, "pond water blocks the player");
    /* walk up into a border tree: blocked */
    tp(&g, 15, 1);
    for (i = 0; i < 40; i++) step(&g, 0, GK_UP, 0, 0, 0, 0);
    CHECK(g.py >= 16, "border trees block the player");
    /* structure footprint blocks */
    tp(&g, 4, 5);
    for (i = 0; i < 60; i++) step(&g, 0, GK_DOWN, 0, 0, 0, 0);
    CHECK(g.py <= 6 * 16, "house footprint blocks the player");
    /* diagonal movement works */
    tp(&g, 12, 12);
    x0 = g.px;
    for (i = 0; i < 20; i++) step(&g, 0, (uint16_t)(GK_RIGHT | GK_DOWN), 0, 0, 0, 0);
    CHECK(g.px > x0, "diagonal movement moves");
    CHECK(g.py < 12 * 16 + 12 + 40, "diagonal movement stays on the map");
}

/* ======================================================================== */
/*  checks: full 5-chapter story from arrival to free play                 */
/* ======================================================================== */

static void test_full_story(void)
{
    Game g;
    int i, rx, ry, rw, rh;
    char buf[128];

    arrival_to_play(&g, 0, 0, 1);   /* 권은우, 피클의 숲, 하늘 */
    CHECK(g.chapter == 1, "story starts at Ch.1");
    CHECK(!(g.flags & F_HAS_AXE) && !(g.flags & F_HAS_ROD) && g.seeds == 0, "no tools before meeting 트래버");

    /* ---------- Chapter 1: 도착 ---------- */
    tp(&g, 10, 10);
    CHECK(game_get_action(&g, NULL) == ACT_TALK, "near 트래버 -> talk action");
    press_a(&g);
    CHECK(g.dlg.active && g.dlg.action == DLG_CH1_INTRO && g.dlg.speaker == CONS_TIEUT, "트래버 welcomes (multi-beat script)");
    CHECK(has_sub(g.dlg.text, "권은우님") && has_sub(g.dlg.text, "피클의 숲"), "welcome line uses name + town");
    dlg_go(&g);
    CHECK(g.dlg.active && g.dlg.script != 0, "Ch.1 continues as a multi-page script");
    CHECK(g.dlg.nchoice == 2 && g.dlg.action == DLG_CH1_WELCOME, "Ch.1 choice: help 트래버");
    CHECK(dlg_choose_touch(&g, 0), "accept the quest");
    CHECK(g.chapter == 2 && (g.flags & (F_HAS_AXE | F_HAS_ROD)) == (F_HAS_AXE | F_HAS_ROD) && g.seeds == SEEDS_START,
          "starter tools (axe/rod/seeds 3) + Ch.2");
    CHECK(has_sub(g.chapter_banner, "제2장"), "Ch.2 banner");
    CHECK(has_sfx(SFX_CHAPTER), "chapter fanfare sfx");
    dlg_go(&g);
    CHECK(!g.dlg.active && g.bot_mode == BOT_HUD, "Ch.1 welcome script ends in HUD");

    /* ---------- Chapter 2: 세 개의 조각 ---------- */
    /* 라임: 꽃 3송이 */
    talk_to(&g, CONS_RIEUL);
    CHECK(g.dlg.active && g.dlg.speaker == CONS_RIEUL, "라임 intro script");
    CHECK(has_sub(g.dlg.text, "라임") || has_sub(g.dlg.text, "정원사"), "라임 introduces herself");
    dlg_go(&g);
    CHECK(g.dlg.nchoice == 2 && g.dlg.action == DLG_LIME_TALK, "라임 quest choice");
    dlg_choose_touch(&g, 1);   /* 조금 이따가: declines for now */
    CHECK(!(g.flags & F_QF_ACTIVE), "declining does not start the flower quest");
    dlg_go(&g);
    talk_to(&g, CONS_RIEUL);
    dlg_go(&g);
    CHECK(dlg_choose_touch(&g, 0), "accept 라임's flower quest");
    CHECK(g.flags & F_QF_ACTIVE, "flower quest active");
    dlg_go(&g);
    /* plant 3 flowers */
    CHECK(g.seeds == 3, "3 seeds in bag");
    for (i = 0; i < BED_COUNT; i++) {
        tp(&g, 15 + i, 12);
        CHECK(game_get_action(&g, NULL) == ACT_FLOWER, "next to flowerbed -> flower action");
        press_a(&g);
        CHECK(g.flower_state[i] == 1, "seed planted -> sprout");
        CHECK(g.quest_flower == i + 1, "flower quest progress counts");
    }
    CHECK(g.seeds == 0, "all 3 seeds used");
    CHECK(has_sfx(SFX_PLANT), "plant sfx");
    /* planting again while sprouting does nothing */
    tp(&g, 15, 12);
    press_a(&g);
    CHECK(g.seeds == 0 && g.flower_state[0] == 1, "cannot replant an occupied bed");
    idle(&g, 160);
    CHECK(g.flower_state[0] == 2 && g.flower_state[1] == 2 && g.flower_state[2] == 2, "all flowers bloom after growing");
    /* 라임 completion */
    talk_to(&g, CONS_RIEUL);
    CHECK(g.dlg.active && g.dlg.speaker == CONS_RIEUL, "라임 completion script starts");
    dlg_go(&g);
    CHECK(!g.dlg.active, "라임 completion script ends");
    CHECK((g.flags & F_QF_DONE) && g.shards == 1, "별빛 조각 1 obtained from 라임");
    CHECK(g.cheer > 0, "cheer rises with the first shard");

    /* 소나: 물고기 2마리 */
    tp(&g, 7, 11);
    press_a(&g);   /* no rod? we have rod from Ch.1 -> fishing starts! cancel it */
    CHECK(g.bot_mode == BOT_FISH, "standing by the pond casts the rod");
    tap_rect(&g, FISH_CANCEL_X, FISH_CANCEL_Y, FISH_CANCEL_W, FISH_CANCEL_H);
    CHECK(g.bot_mode == BOT_HUD, "fishing cancel button returns to HUD");
    talk_to(&g, CONS_SIOT);
    CHECK(g.dlg.active && g.dlg.speaker == CONS_SIOT, "소나 intro script");
    dlg_go(&g);
    CHECK(dlg_choose_touch(&g, 0), "accept 소나's fishing quest");
    CHECK(g.flags & F_QS_ACTIVE, "fishing quest active");
    dlg_go(&g);
    /* catch 2 fish with the real minigame */
    for (i = 0; i < 2; i++) {
        int guard = 0;
        tp(&g, 7, 11);
        CHECK(game_get_action(&g, NULL) == ACT_FISH, "pond edge -> fish action");
        press_a(&g);
        CHECK(g.bot_mode == BOT_FISH && g.fish_phase == 0, "fishing minigame starts (waiting)");
        g.fish_wait = 4;
        while (g.fish_phase == 0 && guard++ < 30) step(&g, 0, 0, 0, 0, 0, 0);
        CHECK(g.fish_phase == 1, "fish bites after the wait");
        CHECK(has_sfx(SFX_BITE), "bite sfx");
        g.fish_bar = g.fish_zone;       /* marker inside the gold zone */
        press_a(&g);
        CHECK(g.fish_phase == 2 && g.fish_kind >= 0, "timed A press catches the fish");
        CHECK(g.fish == i + 1, "fish count increments");
        CHECK(g.quest_fish == i + 1, "소나 quest counts the catch");
        CHECK(has_sfx(SFX_CATCH), "catch sfx");
        idle(&g, 16);
        press_a(&g);
        CHECK(g.bot_mode == BOT_HUD && g.fish_phase == 0, "result screen closes back to HUD");
    }
    /* miss path: press outside the sweet zone */
    tp(&g, 7, 11);
    press_a(&g);
    g.fish_wait = 3;
    for (i = 0; i < 20 && g.fish_phase == 0; i++) step(&g, 0, 0, 0, 0, 0, 0);
    CHECK(g.fish_phase == 1, "second cast bites");
    g.fish_bar = 0;
    g.fish_zone = 80;
    press_a(&g);
    CHECK(g.fish_phase == 2 && g.fish_kind == -1, "pressing outside the zone misses");
    CHECK(g.fish == 2, "a miss does not add a fish");
    idle(&g, 16); press_a(&g);
    CHECK(g.bot_mode == BOT_HUD, "miss result closes");
    /* timeout path */
    tp(&g, 7, 11);
    press_a(&g);
    g.fish_wait = 2;
    for (i = 0; i < 20 && g.fish_phase == 0; i++) step(&g, 0, 0, 0, 0, 0, 0);
    for (i = 0; i < 130 && g.fish_phase == 1; i++) step(&g, 0, 0, 0, 0, 0, 0);
    CHECK(g.fish_phase == 2 && g.fish_kind == -1, "not pressing during the bite window misses");
    idle(&g, 16); press_a(&g);
    /* 소나 completion */
    talk_to(&g, CONS_SIOT);
    dlg_go(&g);
    CHECK(!g.dlg.active && (g.flags & F_QS_DONE) && g.shards == 2, "별빛 조각 2 obtained from 소나");

    /* 도토리: 모으기 3개 */
    talk_to(&g, CONS_DIGEUT);
    CHECK(g.dlg.active && g.dlg.speaker == CONS_DIGEUT, "도토리 intro script");
    dlg_go(&g);
    CHECK(dlg_choose_touch(&g, 0), "accept 도토리's gathering quest");
    CHECK(g.flags & F_QD_ACTIVE, "gather quest active");
    dlg_go(&g);
    for (i = 0; i < 3; i++) {
        int sx, sy;
        spot_center(i, &sx, &sy);
        g.px = sx; g.py = sy; g.cam_x_q8 = g.px << 8; g.camera_snap = 1;
        CHECK(game_get_action(&g, NULL) == ACT_GATHER, "at a sparkle spot -> gather action");
        press_a(&g);
        CHECK((g.gather_mask & (1 << i)) != 0, "spot marked gathered");
        CHECK(g.quest_gather == i + 1, "gather quest counts");
    }
    CHECK(g.wood == 3, "3 wood gathered");
    CHECK(has_sfx(SFX_GATHER), "gather sfx");
    /* berry spot adds berry + coins */
    {
        int sx, sy, coins0 = (int)g.coins;
        spot_center(3, &sx, &sy);
        g.px = sx; g.py = sy; g.cam_x_q8 = g.px << 8; g.camera_snap = 1;
        press_a(&g);
        CHECK(g.berry == 1 && (int)g.coins == coins0 + 3, "berry gives berry + 3c");
        CHECK(game_get_action(&g, NULL) != ACT_GATHER, "gathered spot offers no gather action");
        tp(&g, 12, 14);
        CHECK(game_get_action(&g, NULL) == ACT_NONE, "neutral path tile has no action");
        press_a(&g);
        CHECK(g.berry == 1, "gathered spot cannot be gathered again");
    }
    talk_to(&g, CONS_DIGEUT);
    dlg_go(&g);
    CHECK(!g.dlg.active && (g.flags & F_QD_DONE) && g.shards == 3, "별빛 조각 3 obtained from 도토리");
    CHECK(g.chapter == 3, "3 shards -> auto Ch.3");
    CHECK(has_sub(g.chapter_banner, "제3장"), "Ch.3 banner");
    CHECK(has_sub(g.toast, "모두 모았다"), "Ch.3 intro cutscene played (트래버 tells us to visit ㅋ)");
    CHECK(g.bot_mode == BOT_HUD, "Ch.3 intro ends in HUD");

    /* ---------- Chapter 3: 420 등대 복구 ---------- */
    tp(&g, 18, 6);
    CHECK(game_get_action(&g, NULL) == ACT_SERVER_DOOR, "in front of the server room -> door action");
    press_a(&g);
    CHECK(g.dlg.active && g.dlg.speaker == CONS_KIEUK, "ㅋ 키보드 explains the power core");
    dlg_go(&g);
    CHECK(!g.dlg.active && !(g.flags & F_HAS_PART), "no part yet after talking to ㅋ");
    CHECK(g.chapter == 3, "still Ch.3 before the part");
    /* lighthouse refuses before the part */
    tp(&g, 12, 3);
    CHECK(game_get_action(&g, NULL) == ACT_LIGHTHOUSE, "at the lighthouse -> lighthouse action");
    press_a(&g);
    CHECK(g.dlg.active && g.dlg.nchoice == 0 && !(g.flags & F_LIGHT_LIT), "lighthouse is off before the part");
    dlg_go(&g);
    /* shop gives the part (script kShopPart) */
    tp(&g, 6, 5);
    press_a(&g);
    CHECK(g.dlg.active && g.dlg.speaker == CONS_NIEUN, "shop keeper gives the power core");
    dlg_go(&g);
    CHECK(!g.dlg.active && (g.flags & F_HAS_PART) && !(g.flags & F_PART_GIVEN), "power core received");
    /* give the part to ㅋ */
    tp(&g, 18, 6);
    press_a(&g);
    CHECK(g.dlg.active && g.dlg.speaker == CONS_KIEUK, "ㅋ accepts the power core");
    dlg_go(&g);
    CHECK(!g.dlg.active && (g.flags & F_PART_GIVEN) && !(g.flags & F_HAS_PART), "part delivered to ㅋ");
    /* lighthouse switch: first "잠깐만!", then "올린다!" */
    tp(&g, 12, 3);
    press_a(&g);
    CHECK(g.dlg.active && g.dlg.nchoice == 2 && g.dlg.action == DLG_LIGHTHOUSE_TALK, "lighthouse switch choice");
    dlg_choose_touch(&g, 1);   /* 잠깐만 */
    CHECK(!(g.flags & F_LIGHT_LIT) && g.chapter == 3, "잠깐만 leaves the lighthouse off");
    tp(&g, 12, 3);
    press_a(&g);
    CHECK(dlg_choose_touch(&g, 0), "choose 올린다!");
    CHECK(g.dlg.active && !(g.flags & F_LIGHT_LIT), "lighting cutscene plays first");
    dlg_go(&g);
    CHECK(g.chapter == 4 && (g.flags & F_LIGHT_LIT), "lighthouse lit -> Ch.4");
    CHECK(has_sub(g.chapter_banner, "제4장"), "Ch.4 banner");
    CHECK(has_sfx(SFX_CHAPTER), "Ch.4 fanfare");
    /* golden 420 easter egg: stepping near the lit lighthouse */
    tppx(&g, 192, 64);
    idle(&g, 2);
    CHECK((g.flags & F_GOLD_GLOW) && (g.flags & F_GOLD_UNLOCKED), "near the lit lighthouse triggers 황금 420 glow");
    CHECK(has_sfx(SFX_GOLD), "gold glow sfx");
    CHECK(g.gold_glow_frames > 0, "gold glow animation active");

    /* ---------- Chapter 4: 별빛 축제 준비 ---------- */
    /* quiz: all correct */
    talk_to(&g, CONS_IEUNG);
    CHECK(g.dlg.active && g.dlg.speaker == CONS_IEUNG && has_sub(g.dlg.text, "오목"), "오목이 intro");
    press_a(&g); press_a(&g);   /* next page */
    CHECK(g.dlg.active && has_sub(g.dlg.text, "0승 11패"), "OMEK 0승 11패 joke in intro");
    dlg_go(&g);
    CHECK(g.dlg.nchoice == 2 && g.dlg.action == DLG_OMOK_TALK, "quiz start choice");
    dlg_choose_touch(&g, 1);   /* 다음에 */
    CHECK(!(g.flags & F_QUIZ_DONE), "declining the quiz leaves it undone");
    talk_to(&g, CONS_IEUNG);
    dlg_go(&g);
    dlg_choose_touch(&g, 0);   /* 도전! */
    for (i = 0; i < 3; i++) {
        CHECK(g.dlg.active && g.dlg.action == DLG_QUIZ_Q && g.dlg.arg == i && g.dlg.nchoice == 3, "quiz question shown");
        if (g.dlg.shown < g.dlg.text_len) step(&g, GK_A, GK_A, 0, 0, 0, 0);
        dlg_choose_touch(&g, quiz_ans[i]);
        CHECK(g.dlg.active && g.dlg.action == DLG_QUIZ_CONT, "quiz feedback shown");
        dlg_go(&g);
    }
    CHECK(!g.dlg.active && (g.flags & F_QUIZ_DONE), "3 correct answers -> quiz passed");
    CHECK(g.quiz_correct == 3, "quiz_correct 3");
    /* greet 6 villagers */
    {
        static const int order[6] = { CONS_GIYEOK, CONS_NIEUN, CONS_DIGEUT, CONS_RIEUL, CONS_MIEUM, CONS_BIEUP };
        for (i = 0; i < 6; i++) {
            int c = order[i];
            talk_to(&g, c);
            CHECK(g.dlg.active && g.dlg.action == DLG_GREET_PAGE2 && g.dlg.speaker == c, "ch4 greeting page 1");
            CHECK(has_sub(g.dlg.text, "안녕"), "greeting says 안녕");
            dlg_go(&g);
            CHECK(!g.dlg.active && (g.greet_mask & (1u << c)), "greet mask bit set (2-page greeting played)");
        }
        CHECK(greet_count(&g) == 6, "greet_count 6");
        CHECK(g.cheer == CHEER_MAX, "cheer raised to max by greetings");
    }
    /* 트래버: first "잠깐만!" then "축제 시작!" */
    talk_to(&g, CONS_TIEUT);
    CHECK(g.dlg.active && g.dlg.action == DLG_TRAVER_FEST && g.dlg.nchoice == 2, "트래버 festival offer");
    dlg_choose_touch(&g, 1);   /* 잠깐만 */
    CHECK(g.chapter == 4, "잠깐만 stays in Ch.4");
    talk_to(&g, CONS_TIEUT);
    CHECK(dlg_choose_touch(&g, 0), "축제 시작!");
    CHECK(g.chapter == 5 && day_phase(g.day_time) == TIME_NIGHT, "Ch.5 festival starts at night");
    CHECK(has_sub(g.chapter_banner, "제5장"), "Ch.5 banner");
    CHECK(g.dlg.active && g.dlg.speaker == -1, "festival opener script (narrator)");
    dlg_go(&g);
    CHECK(!g.dlg.active && g.bot_mode == BOT_HUD, "festival opener ends");
    /* villagers stand in a ring around 조합의 나무 */
    {
        int hop, rx2, ry2;
        npc_pos(&g, CONS_GIYEOK, &rx2, &ry2, &hop);
        CHECK((rx2 > 115 && rx2 < 270) && (ry2 > 112 && ry2 < 200), "npc ring around 조합의 나무 in Ch.5");
        CHECK(g.fest_mask == 0, "fest_mask starts empty");
    }

    /* ---------- Chapter 5: all 14 자음 노래 -> finale -> credits ---------- */
    for (i = 0; i < CONS_COUNT; i++) {
        int wx, wy, hop;
        npc_pos(&g, i, &wx, &wy, &hop);
        g.px = wx; g.py = wy; g.cam_x_q8 = g.px << 8; g.camera_snap = 1;
        press_a(&g);
        CHECK(g.dlg.active && g.dlg.action == DLG_FEST_PAGE2 && g.dlg.speaker == i, "festival letter-song page 1");
        CHECK(has_sub(g.dlg.text, cons_glyph[i]), "festival line opens with the Pickle's own consonant");
        dlg_go(&g);
        CHECK((g.fest_mask & (1 << i)) != 0, "fest bit set");
        if (i < CONS_COUNT - 1) CHECK(!g.finale_started && g.bot_mode == BOT_HUD, "finale waits for all 14 lines");
    }
    CHECK(g.finale_started == 1, "all 14 lines heard -> finale starts");
    CHECK(g.bot_mode == BOT_CREDITS && !g.dlg.active, "finale script (우리는 조합한다) -> ending credits");
    CHECK(has_sfx(SFX_CHAPTER), "credits fanfare");
    {
        int fb_ok = 0;
        game_render_top(&g, top_fb); game_render_bottom(&g, bot_fb);
        fb_ok = render_nonuniform(bot_fb) > 500;
        CHECK(fb_ok, "credits screen renders content");
    }
    idle(&g, 30);
    press_a(&g);
    /* ---------- v1.1.0: Ch.5 credits -> immediately Chapter 6 ---------- */
    CHECK(g.chapter == 6 && (g.flags & F_ENDING_SEEN) && (g.flags & F_CH6_STARTED), "Ch.5 credits -> immediately Ch.6");
    CHECK(has_sub(g.chapter_banner, "제6장"), "Ch.6 banner");
    CHECK(g.bot_mode == BOT_DIALOGUE && g.dlg.active, "Ch.6 golden message script starts");
    CHECK(g.dlg.script != 0, "Ch.6 is a multi-page script");
    {
        int saw_msg = 0, saw_kb = 0, guard = 0;
        while (g.dlg.active && guard++ < 120) {
            if (g.dlg.shown >= g.dlg.text_len) {
                if (has_sub(g.dlg.text, "남쪽 수평선 너머") && has_sub(g.dlg.text, "잊힌 자음")) saw_msg = 1;
                if (g.dlg.speaker == CONS_KIEUK) saw_kb = 1;
            }
            step(&g, GK_A, GK_A, 0, 0, 0, 0);
        }
        CHECK(saw_msg, "Ch.6 decodes '남쪽 수평선 너머, 잊힌 자음이 기다린다'");
        CHECK(saw_kb, "ㅋ 키보드 appears in the Ch.6 decode scene");
    }
    CHECK(!g.dlg.active && (g.flags & F_CH6_MESSAGE) && g.bot_mode == BOT_HUD, "Ch.6 golden message decoded -> HUD");
    CHECK(has_sub(g.toast, "황금 메시지 해독 완료"), "Ch.6 decode toast");

    /* ㅍ 피읖이 at the southern dock offers the boat */
    talk_to(&g, CONS_PIEUP);
    CHECK(g.dlg.active && g.dlg.action == DLG_CH6_BOAT && g.dlg.nchoice == 2 && has_sub(g.dlg.text, "출항"), "ㅍ 피읖이 boat offer (Ch.6)");
    CHECK(dlg_choose_touch(&g, 1), "choose 조금 이따가");
    CHECK(g.bot_mode == BOT_HUD && g.area == 0 && g.chapter == 6, "declining the boat keeps us in the village");
    talk_to(&g, CONS_PIEUP);
    CHECK(dlg_choose_touch(&g, 0), "choose 출항한다!");
    CHECK(g.bot_mode == BOT_BOAT && g.boat_dir == 0 && g.boat_frames <= 3, "boat voyage cutscene starts");
    CHECK(has_sfx(SFX_SPLASH) || has_sfx(SFX_CHAPTER), "splash / fanfare aboard the boat");

    /* boat cutscene rendering + animation (rolling-log moonlit waves) */
    idle(&g, 40);
    {
        static uint16_t b1[SCREEN_W * SCREEN_H], b2[SCREEN_W * SCREEN_H];
        game_render_top(&g, top_fb);
        game_render_bottom(&g, bot_fb);
        CHECK(render_nonuniform(top_fb) > 5000 && render_nonuniform(bot_fb) > 1500, "boat cutscene renders rich top + bottom");
        memcpy(b1, top_fb, sizeof(b1));
        g.frames += 20;
        g.boat_frames += 60;
        game_render_top(&g, top_fb);
        memcpy(b2, top_fb, sizeof(b2));
        CHECK(render_diff(b1, b2) > 2000, "boat cutscene waves / island / boat animate");
    }
    idle(&g, BOAT_CUTSCENE_FRAMES + 2);
    CHECK(g.area == 1 && g.chapter == 7 && (g.flags & F_ISLAND_REACHED), "boat arrives at 비밀 섬 -> Ch.7");
    CHECK(has_sub(g.chapter_banner, "제7장"), "Ch.7 banner");
    CHECK(g.bot_mode == BOT_DIALOGUE && g.dlg.active, "island arrival script plays");
    CHECK(g.px == 11 * 16 + 8 && g.py == 15 * 16 + 12, "player lands on the island dock");
    dlg_go(&g);
    CHECK(!g.dlg.active && g.bot_mode == BOT_HUD, "island arrival script ends in HUD");

    /* island map & rendering */
    CHECK(map_char_cur(&g, 0, 0) == '~' && map_char_cur(&g, 11, 15) == '=' && map_char_cur(&g, 14, 14) == 's',
          "island map: ocean, wooden dock, sandy beach");
    CHECK(map_char_area(0, 0, 0) == 'T' && map_char_area(0, 12, 10) == '#', "village map untouched by the island");
    CHECK(!map_walkable(&g, 0, 0) && map_walkable(&g, 11, 15), "island ocean blocks; dock is walkable");
    CHECK(map_walkable(&g, 11, 5) && !map_walkable(&g, 11, 4), "shrine footprint blocks; path in front is walkable");
    CHECK(map_walkable(&g, 14, 14) && !map_walkable(&g, 14, 15), "tidal shore walkable, ocean beyond blocks");
    g.day_time = 800;
    idle(&g, 2);
    {
        static uint16_t a_isl[SCREEN_W * SCREEN_H];
        Game v;
        game_render_top(&g, top_fb);
        game_render_bottom(&g, bot_fb);
        CHECK(render_nonuniform(top_fb) > 5000, "secret island top renders rich rolling-log content");
        CHECK(render_nonuniform(bot_fb) > 2500, "secret island HUD + minimap renders");
        memcpy(a_isl, top_fb, sizeof(a_isl));
        v = g;
        v.area = 0; v.chapter = 1;
        v.px = SPAWN_X; v.py = SPAWN_Y; v.cam_x_q8 = v.px << 8; v.camera_snap = 1;
        v.moving = 0;
        game_render_top(&v, top_fb);
        CHECK(render_diff(a_isl, top_fb) > 8000, "island looks distinctly different from the village");
    }

    /* ㅈ / ㅂ island riddles */
    talk_to(&g, CONS_JIEUT);
    CHECK(g.dlg.active && g.dlg.speaker == CONS_JIEUT, "ㅈ 지읒이 riddle intro");
    dlg_go(&g);
    CHECK(g.dlg.active && g.dlg.action == DLG_RIDDLE_OPEN && g.dlg.nchoice == 2, "ㅈ riddle accept choice");
    dlg_choose_touch(&g, 0);
    CHECK(g.dlg.active && g.dlg.action == DLG_RIDDLE_Q && g.dlg.arg == 0 && g.dlg.nchoice == 3, "ㅈ riddle question shown");
    CHECK(dlg_choose_touch(&g, 1), "answer wrong (ㅁ)");
    CHECK(g.dlg.active && g.dlg.action == DLG_RIDDLE_FB && !(g.riddle_mask & 1), "wrong answer gives no riddle bit");
    dlg_go(&g);
    CHECK(!(g.riddle_mask & 1) && !(g.flags & F_RUNE_RIDDLE), "no rune after a wrong riddle answer");
    talk_to(&g, CONS_JIEUT);
    dlg_go(&g);
    dlg_choose_touch(&g, 0);
    CHECK(dlg_choose_touch(&g, 0), "answer ㅃ (correct)");
    CHECK((g.riddle_mask & 1) && g.dlg.action == DLG_RIDDLE_FB, "ㅈ riddle solved");
    dlg_go(&g);
    CHECK(!(g.flags & F_RUNE_RIDDLE), "riddle rune needs BOTH ㅈ and ㅂ");
    talk_to(&g, CONS_BIEUP);
    CHECK(g.dlg.active && g.dlg.speaker == CONS_BIEUP, "ㅂ 비읍이 riddle intro");
    dlg_go(&g);
    dlg_choose_touch(&g, 0);
    CHECK(dlg_choose_touch(&g, 0), "answer 조합의 마음 (correct)");
    CHECK((g.riddle_mask & 2) && g.dlg.action == DLG_RIDDLE_FB, "ㅂ riddle solved");
    dlg_go(&g);
    CHECK((g.flags & F_RUNE_RIDDLE) && (g.rune_mask & 1), "both riddles -> ancient rune 1");
    CHECK(has_sfx(SFX_GOLD), "rune fanfare");

    /* island fishing: -4어, 황금 420 상어, 420 도미 */
    {
        uint32_t seed_shark = find_seed(0, 9), seed_m4 = find_seed(10, 37), seed_domi = find_seed(38, 99);
        tp(&g, 14, 14);
        CHECK(game_get_action(&g, NULL) == ACT_FISH, "island tidal shore -> fish action");
        press_a(&g);
        CHECK(g.bot_mode == BOT_FISH && g.fish_phase == 0, "island fishing minigame starts");
        g.fish_wait = 3;
        idle(&g, 6);
        CHECK(g.fish_phase == 1, "island fish bites");
        g.rng = seed_m4;
        g.fish_bar = g.fish_zone;
        press_a(&g);
        CHECK(g.fish_phase == 2 && g.fish_kind == 4 && g.fish_m4 == 1, "caught -4어 (kind 4)");
        CHECK((g.flags & F_RUNE_FISH) && (g.rune_mask & 2), "first rare island fish -> ancient rune 2");
        CHECK(has_sfx(SFX_GOLD) && has_sfx(SFX_CATCH), "rare fish rune + catch sfx");
        idle(&g, 16);
        press_a(&g);
        CHECK(g.bot_mode == BOT_HUD && g.fish_phase == 0, "island fish result closes");

        tp(&g, 14, 14);
        press_a(&g);
        g.fish_wait = 3;
        idle(&g, 6);
        CHECK(g.fish_phase == 1, "second island cast bites");
        g.rng = seed_shark;
        g.fish_bar = g.fish_zone;
        press_a(&g);
        CHECK(g.fish_phase == 2 && g.fish_kind == 5 && g.fish_shark == 1, "caught 황금 420 상어 (kind 5)");
        CHECK(has_sub(g.toast, "황금 420 상어"), "shark catch toast names 황금 420 상어");
        idle(&g, 16);
        press_a(&g);
        CHECK(g.bot_mode == BOT_HUD, "shark result closes");

        tp(&g, 14, 14);
        press_a(&g);
        g.fish_wait = 3;
        idle(&g, 6);
        g.rng = seed_domi;
        g.fish_bar = g.fish_zone;
        press_a(&g);
        CHECK(g.fish_phase == 2 && g.fish_kind == 3 && g.fish_m4 == 1 && g.fish_shark == 1, "caught 420 도미 (kind 3, common island fish)");
        idle(&g, 16);
        press_a(&g);
        CHECK(g.bot_mode == BOT_HUD, "common island fish result closes");
    }

    /* three ancient braziers -> rune 3 -> ㅃ awakening */
    {
        static const int btx[3] = { 8, 14, 12 };
        static const int bty[3] = { 5, 5, 7 };
        for (i = 0; i < BRAZIER_COUNT; i++) {
            tp(&g, btx[i], bty[i]);
            CHECK(game_get_action(&g, NULL) == ACT_BRAZIER, "brazier tile -> ACT_BRAZIER");
            press_a(&g);
            CHECK((g.brazier_mask & (1 << i)) != 0, "brazier lit");
            if (i < 2) CHECK(!g.dlg.active, "lighting a brazier is immediate");
        }
        CHECK(g.brazier_mask == 7 && (g.rune_mask & 4) && (g.flags & F_RUNE_BRAZIER), "3 braziers -> ancient rune 3");
        CHECK(g.rune_mask == 7, "all 3 ancient runes gathered");
        CHECK(g.dlg.active && (g.flags & F_SSANG_AWAKENED), "all 3 runes -> ㅃ awakening script auto-starts");
        {
            int saw_ssang = 0, guard = 0;
            while (g.dlg.active && guard++ < 120) {
                if (g.dlg.speaker == CONS_SSANG) saw_ssang = 1;
                step(&g, GK_A, GK_A, 0, 0, 0, 0);
            }
            CHECK(saw_ssang, "빠밤이 speaks with her own CONS_SSANG portrait");
        }
        CHECK(g.chapter == 8 && (g.flags & F_CH8_STARTED) && g.bot_mode == BOT_HUD, "awakening script ends -> Ch.8");
        CHECK(has_sub(g.chapter_banner, "제8장"), "Ch.8 banner");
        CHECK(npc_active(&g, CONS_SSANG), "ㅃ 빠밤이 active on the island");
    }
    talk_to(&g, CONS_SSANG);
    CHECK(g.dlg.active && g.dlg.speaker == CONS_SSANG && has_sub(g.dlg.text, "빠밤"), "talk to ㅃ 빠밤이");
    dlg_go(&g);
    CHECK(g.friendship[CONS_SSANG] >= 1, "ㅃ friendship heart");
    /* blink frame difference for the 3D ㅃ sprite */
    {
        static uint16_t p1[SCREEN_W * SCREEN_H];
        tp(&g, 11, 6);
        g.frames = 100;
        game_render_top(&g, p1);
        g.frames = 100 + 23;   /* mirrored blink phase for ㅃ */
        game_render_top(&g, top_fb);
        CHECK(render_diff(p1, top_fb) > 20, "awakened ㅃ sprite blinks on the island");
    }

    /* 조합의 제단 -> true ending */
    tp(&g, 11, 5);
    CHECK(game_get_action(&g, NULL) == ACT_SHRINE, "shrine front -> ACT_SHRINE");
    press_a(&g);
    CHECK(g.dlg.active && g.dlg.action == DLG_SHRINE_TALK && g.dlg.nchoice == 2, "shrine activation choice");
    CHECK(dlg_choose_touch(&g, 1), "choose 잠깐만");
    CHECK(g.bot_mode == BOT_HUD && g.chapter == 8 && !(g.flags & F_SHRINE_DONE), "잠깐만 stays in Ch.8");
    tp(&g, 11, 5);
    press_a(&g);
    CHECK(dlg_choose_touch(&g, 0), "choose 제단을 깨운다!");
    CHECK(g.dlg.active && g.dlg.script != 0, "shrine memory script plays");
    {
        int saw_code = 0, guard = 0;
        while (g.dlg.active && guard++ < 140) {
            if (g.dlg.shown >= g.dlg.text_len && has_sub(g.dlg.text, "우리가 함께 만든 모든 순간이 하나의 코드다")) saw_code = 1;
            step(&g, GK_A, GK_A, 0, 0, 0, 0);
        }
        CHECK(saw_code, "final secret memory revealed: '우리가 함께 만든 모든 순간이 하나의 코드다'");
    }
    CHECK(g.bot_mode == BOT_TRUE_ENDING && (g.flags & F_SHRINE_DONE), "shrine activated -> grand golden fireworks true ending");
    CHECK(has_sfx(SFX_GOLD), "true ending golden fanfare");
    idle(&g, 60);
    {
        static uint16_t t1[SCREEN_W * SCREEN_H];
        game_render_top(&g, top_fb);
        game_render_bottom(&g, bot_fb);
        CHECK(render_nonuniform(top_fb) > 5000 && render_nonuniform(bot_fb) > 2500, "true ending fireworks scene renders rich top + bottom");
        memcpy(t1, top_fb, sizeof(t1));
        g.frames += 24;
        game_render_top(&g, top_fb);
        CHECK(render_diff(t1, top_fb) > 1500, "true ending fireworks animate");
    }
    idle(&g, 50);
    press_a(&g);
    CHECK(g.bot_mode == BOT_CREDITS, "true ending -> upgraded credits");
    idle(&g, 40);
    press_a(&g);
    CHECK(g.chapter == CHAPTER_FREE && (g.flags & F_TRUE_ENDING) && (g.flags & F_ISLAND_FREE) && g.bot_mode == BOT_HUD,
          "true ending credits -> free play + 비밀 섬 자유 여행 unlocked");
    CHECK(has_sub(g.toast, "자유 여행") || has_sub(g.toast, "성소"), "true ending unlock toast");
    CHECK(has_sub(g.chapter_banner, "자유 놀이"), "free play banner after true ending");
    CHECK(g.area == 1, "free play continues on the secret island");

    /* free travel + 황금 420 island lantern toggle */
    tp(&g, 15, 7);
    CHECK(game_get_action(&g, NULL) == ACT_LANTERN, "island lantern -> ACT_LANTERN");
    {
        int was = (g.flags & F_ISLAND_LANTERN) != 0;
        press_a(&g);
        CHECK(!g.dlg.active && ((g.flags & F_ISLAND_LANTERN) != 0) != was, "황금 420 lantern toggles immediately");
        CHECK(has_sfx(SFX_GOLD) || has_sfx(SFX_CLICK), "lantern toggle sfx");
        press_a(&g);
        CHECK(((g.flags & F_ISLAND_LANTERN) != 0) == was, "lantern toggles back");
    }
    talk_to(&g, CONS_PIEUP);
    CHECK(g.dlg.active && g.dlg.action == DLG_CH6_BOAT && g.dlg.arg == 1, "island ㅍ offers the return boat anytime");
    CHECK(dlg_choose_touch(&g, 0), "sail back to 피클의 숲");
    CHECK(g.bot_mode == BOT_BOAT && g.boat_dir == 1, "return boat cutscene starts");
    idle(&g, BOAT_CUTSCENE_FRAMES + 2);
    CHECK(g.area == 0 && g.chapter == CHAPTER_FREE && g.bot_mode == BOT_HUD, "back in 피클의 숲 free play");
    CHECK(g.px == 10 * 16 + 8 && g.py == 16 * 16 + 12, "village dock landing spot");
    talk_to(&g, CONS_PIEUP);
    CHECK(g.dlg.active && g.dlg.action == DLG_CH6_BOAT && g.dlg.arg == 0, "village ㅍ offers the island boat anytime");
    CHECK(dlg_choose_touch(&g, 0), "sail to the secret island again");
    idle(&g, BOAT_CUTSCENE_FRAMES + 2);
    CHECK(g.area == 1 && g.chapter == CHAPTER_FREE && g.bot_mode == BOT_HUD, "비밀 섬 <-> 피클의 숲 free travel works both ways");
    /* village free-play fishing & chat still work */
    {
        /* dex legendary ㅃ chip */
        g.bot_mode = BOT_DEX;
        g.dex_sel = 0;
        {
            int lx, ly, lw, lh;
            dex_legend_rect(&lx, &ly, &lw, &lh);
            tap_rect(&g, lx, ly, lw, lh);
            CHECK(g.dex_sel == CONS_SSANG, "dex legendary ㅃ chip is selectable");
            game_render_bottom(&g, bot_fb);
            CHECK(render_nonuniform(bot_fb) > 1500, "dex with ㅃ 빠밤이 chip renders");
        }
        g.bot_mode = BOT_HUD;
    }
    /* full v2 save roundtrip of the true-ending island state */
    {
        uint8_t sbuf[SAVE_FILE_SIZE];
        Game h;
        int m = game_export_save(&g, sbuf, (int)sizeof(sbuf));
        CHECK(m == SAVE_FILE_SIZE && SAVE_FILE_SIZE == 160, "island free-play save exports v2 (160 bytes)");
        game_init(&h);
        game_set_save_available(&h, 1);
        CHECK(game_import_save(&h, sbuf, m) == 1 && h.area == 1 && h.chapter == CHAPTER_FREE,
              "true-ending island save imports");
        CHECK((h.flags & (F_ENDING_SEEN | F_CH6_STARTED | F_CH6_MESSAGE | F_ISLAND_REACHED |
                          F_RUNE_RIDDLE | F_RUNE_FISH | F_RUNE_BRAZIER | F_SSANG_AWAKENED |
                          F_CH8_STARTED | F_SHRINE_DONE | F_TRUE_ENDING | F_ISLAND_FREE)) ==
              (g.flags & (F_ENDING_SEEN | F_CH6_STARTED | F_CH6_MESSAGE | F_ISLAND_REACHED |
                          F_RUNE_RIDDLE | F_RUNE_FISH | F_RUNE_BRAZIER | F_SSANG_AWAKENED |
                          F_CH8_STARTED | F_SHRINE_DONE | F_TRUE_ENDING | F_ISLAND_FREE)),
              "expansion flags roundtrip");
        CHECK(h.rune_mask == 7 && h.brazier_mask == 7 && h.riddle_mask == 3 &&
              h.fish_m4 == g.fish_m4 && h.fish_shark == g.fish_shark &&
              h.friendship[CONS_SSANG] == g.friendship[CONS_SSANG] && h.migrated_v1 == 0,
              "island runes/braziers/riddles/fish/ㅃ friendship roundtrip");
    }
    (void)rx; (void)ry; (void)rw; (void)rh; (void)buf;
}

/* quiz fail + retry path in a fresh ch4 state */
static void test_quiz_fail_retry(void)
{
    Game g;
    int i;
    arrival_to_play(&g, 0, 0, 0);
    g.chapter = 4;
    g.day_time = 600;
    talk_to(&g, CONS_IEUNG);
    dlg_go(&g);
    dlg_choose_touch(&g, 0);
    for (i = 0; i < 3; i++) {
        int wrong = (quiz_ans[i] + 1) % 3;
        CHECK(g.dlg.active && g.dlg.action == DLG_QUIZ_Q, "quiz question (fail path)");
        if (g.dlg.shown < g.dlg.text_len) step(&g, GK_A, GK_A, 0, 0, 0, 0);
        dlg_choose_touch(&g, wrong);
        dlg_go(&g);
    }
    CHECK(!g.dlg.active && !(g.flags & F_QUIZ_DONE), "all wrong -> quiz not passed");
    CHECK(g.quiz_idx == 0 && g.quiz_correct == 0, "quiz resets for a retry");
    /* retry with 2 correct, 1 wrong -> pass */
    talk_to(&g, CONS_IEUNG);
    dlg_go(&g);
    dlg_choose_touch(&g, 0);
    for (i = 0; i < 3; i++) {
        int pick = (i == 1) ? (quiz_ans[i] + 1) % 3 : quiz_ans[i];
        if (g.dlg.shown < g.dlg.text_len) step(&g, GK_A, GK_A, 0, 0, 0, 0);
        dlg_choose_touch(&g, pick);
        dlg_go(&g);
    }
    CHECK(!g.dlg.active && (g.flags & F_QUIZ_DONE), "2 of 3 correct passes the quiz");
}

/* chapter 5 auto-finale when the festival timer runs out */
static void test_festival_auto(void)
{
    Game g;
    int i;
    arrival_to_play(&g, 0, 0, 0);
    g.flags |= F_LIGHT_LIT;
    game_start_festival(&g);
    dlg_go(&g);
    CHECK(g.chapter == 5 && !g.finale_started, "festival running");
    /* step until just before the timer, then let it fire */
    for (i = 0; i < FESTIVAL_FRAMES + 2 && !g.finale_started; i++) step(&g, 0, 0, 0, 0, 0, 0);
    CHECK(g.finale_started == 1 && g.dlg.active, "festival timer auto-starts the finale");
    dlg_go(&g);
    CHECK(g.bot_mode == BOT_CREDITS, "auto finale reaches credits");
    /* auto finish after the credits cap -> Ch.6 golden message script */
    idle(&g, CREDITS_LEN + 260);
    CHECK(g.chapter == 6 && (g.flags & F_ENDING_SEEN) && (g.flags & F_CH6_STARTED), "credits auto-finish into Chapter 6");
    CHECK(g.dlg.active && g.dlg.script != 0 && g.bot_mode == BOT_DIALOGUE, "Ch.6 golden message script auto-starts");
}

/* ======================================================================== */
/*  checks: house interior, bag, dex, hud buttons                          */
/* ======================================================================== */

static void test_house_bag_dex(void)
{
    Game g;
    int rx, ry, rw, rh, i;
    arrival_to_play(&g, 0, 0, 0);
    g.coins = 200;

    /* enter the house */
    tp(&g, 4, 8);
    CHECK(game_get_action(&g, NULL) == ACT_HOUSE_DOOR, "house door action");
    press_a(&g);
    CHECK(g.bot_mode == BOT_HOUSE, "house door enters the interior");
    CHECK(has_sfx(SFX_OPEN), "door sfx");

    /* touch buy desk (20c) */
    furn_slot_rect(0, &rx, &ry, &rw, &rh);
    tap_rect(&g, rx, ry, rw, rh);
    CHECK((g.furn_owned & 1) && (g.furn_placed & 1) && g.coins == 180, "buy 책상: 20c, placed");
    CHECK(has_sfx(SFX_BUY), "buy sfx");
    /* toggle placed twice */
    tap_rect(&g, rx, ry, rw, rh);
    CHECK((g.furn_owned & 1) && !(g.furn_placed & 1), "tap again un-places");
    tap_rect(&g, rx, ry, rw, rh);
    CHECK((g.furn_owned & 1) && (g.furn_placed & 1) && g.coins == 180, "tap again re-places for free");
    /* keyboard buy bed */
    g.house_sel = 1;
    press_a(&g);
    CHECK((g.furn_owned & 2) && (g.furn_placed & 2) && g.coins == 140, "keyboard A buys 침대 40c");
    /* buy fish tank and mini server */
    furn_slot_rect(2, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
    furn_slot_rect(3, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
    CHECK(g.furn_owned == 0x0F && g.furn_placed == 0x0F && g.coins == 0, "all 4 furniture owned + placed (200c spent)");
    /* not enough coins */
    g.furn_owned = 0; g.furn_placed = 0; g.coins = 5;
    furn_slot_rect(3, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
    CHECK(!(g.furn_owned & 8) && g.coins == 5 && has_sfx(SFX_ERROR), "cannot buy without coins");
    /* close via button & via B */
    tap_rect(&g, HOUSE_CLOSE_X, HOUSE_CLOSE_Y, HOUSE_CLOSE_W, HOUSE_CLOSE_H);
    CHECK(g.bot_mode == BOT_HUD, "나가기 closes the house");
    tp(&g, 4, 8); press_a(&g);
    press_b(&g);
    CHECK(g.bot_mode == BOT_HUD, "B closes the house");

    /* HUD quick buttons */
    for (i = 0; i < 4; i++) hud_btn_rect(i, &rx, &ry, &rw, &rh);
    /* bag button */
    hud_btn_rect(0, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
    CHECK(g.bot_mode == BOT_BAG, "HUD button 0 opens 가방");
    tap_rect(&g, HOUSE_CLOSE_X, HOUSE_CLOSE_Y, HOUSE_CLOSE_W, HOUSE_CLOSE_H);
    CHECK(g.bot_mode == BOT_HUD, "bag 닫기 returns to HUD");
    /* X opens bag, X closes */
    tppx(&g, SPAWN_X, SPAWN_Y);
    step(&g, GK_X, GK_X, 0, 0, 0, 0);
    CHECK(g.bot_mode == BOT_BAG, "X opens bag");
    press_b(&g);
    CHECK(g.bot_mode == BOT_HUD, "B closes bag");
    /* dex button */
    hud_btn_rect(1, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
    CHECK(g.bot_mode == BOT_DEX, "HUD button 1 opens 도감");
    {
        int cx, cy, cw, ch;
        dex_cell_rect(5, &cx, &cy, &cw, &ch); tap_rect(&g, cx, cy, cw, ch);
        CHECK(g.dex_sel == 5, "tap selects dex entry");
        dex_cell_rect(13, &cx, &cy, &cw, &ch); tap_rect(&g, cx, cy, cw, ch);
        CHECK(g.dex_sel == 13, "tap selects last dex entry");
        step(&g, GK_DOWN, GK_DOWN, 0, 0, 0, 0);
        CHECK(g.dex_sel == 13, "dpad down clamps at the last row");
        step(&g, GK_UP, GK_UP, 0, 0, 0, 0);
        CHECK(g.dex_sel == 11, "dpad up moves 2 cells");
        step(&g, GK_LEFT, GK_LEFT, 0, 0, 0, 0);
        CHECK(g.dex_sel == 10, "dpad left moves one column");
    }
    tap_rect(&g, DEX_CLOSE_X, DEX_CLOSE_Y, DEX_CLOSE_W, DEX_CLOSE_H);
    CHECK(g.bot_mode == BOT_HUD, "dex 닫기 returns to HUD");
    step(&g, GK_Y, GK_Y, 0, 0, 0, 0);
    CHECK(g.bot_mode == BOT_DEX, "Y opens dex");
    press_b(&g);
    CHECK(g.bot_mode == BOT_HUD, "B closes dex");
    /* action button triggers the contextual action (talk) */
    tp_npc(&g, CONS_GIYEOK);
    hud_btn_rect(2, &rx, &ry, &rw, &rh); tap_rect(&g, rx, ry, rw, rh);
    CHECK(g.dlg.active && g.dlg.speaker == CONS_GIYEOK, "HUD 행동 button talks to the nearby Pickle");
    dlg_go(&g);
    /* save button issues a manual save request */
    sfx_clear();
    hud_btn_rect(3, &rx, &ry, &rw, &rh);
    step(&g, 0, 0, 1, 1, rx + rw / 2, ry + rh / 2);
    CHECK(has_sub(g.toast, "저장 완료") && has_sfx(SFX_SAVE), "저장 button saves and toasts");
}

/* ======================================================================== */
/*  checks: save file round-trip & corruption rejection                    */
/* ======================================================================== */

static void test_save(void)
{
    Game g, h;
    uint8_t buf[SAVE_FILE_SIZE], orig[SAVE_FILE_SIZE];
    int n, i;

    arrival_to_play(&g, 0, 0, 2);
    /* populate a rich state */
    g.px = 264; g.py = 180; g.coins = 321; g.rng = 0x11223344u; g.day_time = 1234;
    g.chapter = 3; g.seeds = 2; g.wood = 5; g.berry = 4; g.fish = 7; g.fish_m2 = 2; g.fish_gold = 1;
    g.shards = 2; g.quest_flower = 3; g.quest_fish = 2; g.quest_gather = 3; g.cheer = 77;
    g.flags |= F_HAS_AXE | F_HAS_ROD | F_QF_ACTIVE | F_QF_DONE | F_QS_ACTIVE | F_QS_DONE | F_QD_ACTIVE;
    g.greet_mask = 0x0155; g.met_mask = 0x2AAA;
    for (i = 0; i < CONS_COUNT; i++) g.friendship[i] = (uint8_t)(i % 6);
    g.flower_state[0] = 1; g.flower_state[1] = 2; g.flower_state[2] = 2;
    g.gather_mask = 0x2B; g.furn_owned = 0x0D; g.furn_placed = 0x09; g.quiz_idx = 2;
    g.player_color = PC_PINK;

    n = game_export_save(&g, buf, (int)sizeof(buf));
    CHECK(n == SAVE_FILE_SIZE && SAVE_FILE_SIZE == 160, "save v2 is 160 bytes");
    CHECK(buf[0] == 'P' && buf[1] == 'K' && buf[2] == 'F' && buf[3] == 'R', "magic PKFR");
    CHECK(buf[4] == 2 && buf[5] == 0 && buf[6] == 160 && buf[7] == 0, "version 2, size 160");
    CHECK(buf[SAVE_OFF_AREA] == 0 && buf[SAVE_OFF_RUNE_MASK] == 0 && buf[SAVE_OFF_BRAZIER_MASK] == 0 &&
          buf[SAVE_OFF_RIDDLE_MASK] == 0 && buf[SAVE_OFF_FISH_M4] == 0 && buf[SAVE_OFF_FISH_SHARK] == 0 &&
          buf[SAVE_OFF_FRIEND_SSANG] == 0 &&
          get16_test(buf + SAVE_OFF_FLAGS32) == get16_test(buf + SAVE_OFF_FLAGS) &&
          get16_test(buf + SAVE_OFF_FLAGS32 + 2) == 0,
          "v2 extension block starts empty for a village save (flags32 mirrors low16)");
    {
        uint32_t crc = game_crc32(buf + 12, SAVE_FILE_SIZE - 12);
        uint32_t stored = (uint32_t)buf[8] | ((uint32_t)buf[9] << 8) | ((uint32_t)buf[10] << 16) | ((uint32_t)buf[11] << 24);
        CHECK(stored == crc, "CRC32 matches payload");
    }
    CHECK(game_export_save(&g, buf, SAVE_FILE_SIZE - 1) == 0, "export rejects short buffer");
    CHECK(game_export_save(&g, NULL, SAVE_FILE_SIZE) == 0, "export rejects NULL buffer");
    CHECK(game_export_save(NULL, buf, SAVE_FILE_SIZE) == 0, "export rejects NULL game");
    n = game_export_save(&g, buf, (int)sizeof(buf));
    memcpy(orig, buf, SAVE_FILE_SIZE);

    game_init(&h);
    game_set_save_available(&h, 1);
    CHECK(game_import_save(&h, buf, n) == 1, "valid save imports");
    CHECK(h.save_loaded == 1, "save_loaded set");
    CHECK(h.px == 264 && h.py == 180 && h.coins == 321 && h.rng == 0x11223344u && h.day_time == 1234, "pos/coins/rng/daytime roundtrip");
    CHECK(h.chapter == 3 && h.seeds == 2 && h.wood == 5 && h.berry == 4 && h.fish == 7 && h.fish_m2 == 2 && h.fish_gold == 1,
          "chapter/items roundtrip");
    CHECK(h.shards == 2 && h.quest_flower == 3 && h.quest_fish == 2 && h.quest_gather == 3 && h.cheer == 77, "quest counters roundtrip");
    CHECK(h.flags == g.flags && h.greet_mask == 0x0155 && h.met_mask == 0x2AAA, "flags/masks roundtrip");
    CHECK(memcmp(h.friendship, g.friendship, CONS_COUNT) == 0, "friendship roundtrip");
    CHECK(h.flower_state[0] == 1 && h.flower_state[1] == 2 && h.flower_state[2] == 2, "flower state roundtrip");
    CHECK(h.gather_mask == 0x2B && h.furn_owned == 0x0D && h.furn_placed == 0x09 && h.quiz_idx == 2 && h.player_color == PC_PINK,
          "gather/furniture/quiz/color roundtrip");
    CHECK(strcmp(h.player_name, g.player_name) == 0 && strcmp(h.town_name, g.town_name) == 0, "names roundtrip");
    CHECK(memcmp(buf, orig, SAVE_FILE_SIZE) == 0, "import does not modify the input buffer");
    /* re-export identical */
    {
        uint8_t again[SAVE_FILE_SIZE];
        int m = game_export_save(&h, again, (int)sizeof(again));
        CHECK(m == SAVE_FILE_SIZE && memcmp(again, orig, SAVE_FILE_SIZE) == 0, "re-export is byte identical");
    }
    /* continue from title enters the saved state */
    h.state = ST_TITLE;
    CHECK(game_continue(&h) == 1 && h.state == ST_PLAY && h.bot_mode == BOT_HUD, "continue loads the saved game");

    /* ---- corruption rejection (with CRC fixed) ---- */
    {
        struct { int kind; int off; uint32_t val; const char *msg; } bads[] = {
            { 0, 0, 0, "bad magic rejected" },
            { 1, 0, 0, "payload flip without CRC fix rejected" },
            { 2, 4, 3, "version 3 rejected" },
            { 3, 6, 119, "size field 119 rejected" },
            { 3, SAVE_OFF_CHAPTER, 0, "chapter 0 rejected" },
            { 3, SAVE_OFF_CHAPTER, 10, "chapter 10 rejected" },
            { 4, SAVE_OFF_AREA, 2, "area 2 rejected" },
            { 4, SAVE_OFF_RUNE_MASK, 8, "rune mask bit 3 rejected" },
            { 4, SAVE_OFF_BRAZIER_MASK, 8, "brazier mask bit 3 rejected" },
            { 4, SAVE_OFF_RIDDLE_MASK, 4, "riddle mask bit 2 rejected" },
            { 4, SAVE_OFF_FISH_M4, 8, "fish_m4 > fish rejected" },
            { 4, SAVE_OFF_FISH_SHARK, 8, "fish_shark > fish rejected" },
            { 4, SAVE_OFF_FRIEND_SSANG, 6, "ㅃ friendship 6 rejected" },
            { 4, SAVE_OFF_AREA, 1, "island area without F_ISLAND_REACHED rejected" },
            { 3, SAVE_OFF_DAYTIME, DAY_CYCLE, "day_time out of range rejected" },
            { 4, SAVE_OFF_SEEDS, 200, "seeds 200 rejected" },
            { 4, SAVE_OFF_WOOD, 100, "wood 100 rejected" },
            { 4, SAVE_OFF_BERRY, 100, "berry 100 rejected" },
            { 4, SAVE_OFF_FISH, 100, "fish 100 rejected" },
            { 4, SAVE_OFF_FISH_M2, 8, "fish_m2 > fish rejected" },
            { 4, SAVE_OFF_FISH_GOLD, 8, "fish_gold > fish rejected" },
            { 4, SAVE_OFF_SHARDS, 4, "shards 4 rejected" },
            { 4, SAVE_OFF_Q_FLOWER, 4, "quest_flower 4 rejected" },
            { 4, SAVE_OFF_Q_FISH, 3, "quest_fish 3 rejected" },
            { 4, SAVE_OFF_Q_GATHER, 4, "quest_gather 4 rejected" },
            { 4, SAVE_OFF_CHEER, 101, "cheer 101 rejected" },
            { 5, SAVE_OFF_COINS, (uint32_t)COINS_MAX + 1, "coins too big rejected" },
            { 5, SAVE_OFF_PX, 400, "px out of world rejected" },
            { 5, SAVE_OFF_PY, 300, "py out of world rejected" },
            { 4, SAVE_OFF_PCOLOR, 4, "player color 4 rejected" },
            { 4, SAVE_OFF_GATHER, 0x40, "gather mask bit 6 rejected" },
            { 4, SAVE_OFF_FURN_OWNED, 0x10, "furn owned bit 4 rejected" },
            { 4, SAVE_OFF_FURN_PLACED, 0x10, "furn placed bit 4 rejected" },
            { 4, SAVE_OFF_QUIZ_IDX, 4, "quiz_idx 4 rejected" },
            { 4, SAVE_OFF_FRIEND, 6, "friendship 6 rejected" },
            { 4, SAVE_OFF_FLOWERS, 3, "flower_state 3 rejected" },
            { 4, SAVE_OFF_RESERVED, 1, "reserved byte non-zero rejected" },
            { 4, SAVE_OFF_PNAME, 0, "empty player name rejected" }
        };
        int cnt = (int)(sizeof(bads) / sizeof(bads[0]));
        for (i = 0; i < cnt; i++) {
            uint8_t bad[SAVE_FILE_SIZE];
            memcpy(bad, orig, SAVE_FILE_SIZE);
            if (bads[i].kind == 0) bad[bads[i].off] ^= 0xFFu;
            else if (bads[i].kind == 1) bad[40] ^= 0x55u;
            else if (bads[i].kind == 2) { bad[4] = (uint8_t)bads[i].val; bad[5] = 0; }
            else if (bads[i].kind == 3) { bad[bads[i].off] = (uint8_t)(bads[i].val & 0xFF); bad[bads[i].off + 1] = (uint8_t)(bads[i].val >> 8); }
            else if (bads[i].kind == 4) bad[bads[i].off] = (uint8_t)bads[i].val;
            else {
                bad[bads[i].off] = (uint8_t)(bads[i].val & 0xFF);
                bad[bads[i].off + 1] = (uint8_t)((bads[i].val >> 8) & 0xFF);
                bad[bads[i].off + 2] = (uint8_t)((bads[i].val >> 16) & 0xFF);
                bad[bads[i].off + 3] = (uint8_t)((bads[i].val >> 24) & 0xFF);
            }
            if (bads[i].kind != 0 && bads[i].kind != 1 && strcmp(bads[i].msg, "empty player name rejected") != 0) {
                uint32_t crc = game_crc32(bad + 12, SAVE_FILE_SIZE - 12);
                bad[8] = (uint8_t)crc; bad[9] = (uint8_t)(crc >> 8); bad[10] = (uint8_t)(crc >> 16); bad[11] = (uint8_t)(crc >> 24);
            }
            if (strcmp(bads[i].msg, "empty player name rejected") == 0) {
                memset(bad + SAVE_OFF_PNAME, 0, SAVE_NAME_CAP);
                uint32_t crc = game_crc32(bad + 12, SAVE_FILE_SIZE - 12);
                bad[8] = (uint8_t)crc; bad[9] = (uint8_t)(crc >> 8); bad[10] = (uint8_t)(crc >> 16); bad[11] = (uint8_t)(crc >> 24);
            }
            game_init(&h);
            h.coins = 77;
            h.chapter = 1;
            CHECK(game_import_save(&h, bad, SAVE_FILE_SIZE) == 0, bads[i].msg);
            CHECK(h.coins == 77 && h.chapter == 1 && h.save_loaded == 0, "rejected save leaves the game untouched");
        }
        /* flags: HAS_PART and PART_GIVEN together */
        memcpy(buf, orig, SAVE_FILE_SIZE);
        {
            uint16_t fl = (uint16_t)(get16_test(buf + SAVE_OFF_FLAGS) | F_HAS_PART | F_PART_GIVEN);
            put16_test(buf + SAVE_OFF_FLAGS, fl);
            put32_test(buf + SAVE_OFF_FLAGS32, (uint32_t)fl | (uint32_t)get16_test(buf + SAVE_OFF_FLAGS32 + 2) << 16);
            fix_crc_buf(buf, SAVE_FILE_SIZE);
            game_init(&h); h.coins = 77;
            CHECK(game_import_save(&h, buf, SAVE_FILE_SIZE) == 0, "has_part + part_given together rejected");
        }
        /* gold glow without unlock */
        memcpy(buf, orig, SAVE_FILE_SIZE);
        {
            uint16_t fl = (uint16_t)((get16_test(buf + SAVE_OFF_FLAGS) | F_GOLD_GLOW) & ~F_GOLD_UNLOCKED);
            put16_test(buf + SAVE_OFF_FLAGS, fl);
            put32_test(buf + SAVE_OFF_FLAGS32, (uint32_t)fl);
            fix_crc_buf(buf, SAVE_FILE_SIZE);
            game_init(&h); h.coins = 77;
            CHECK(game_import_save(&h, buf, SAVE_FILE_SIZE) == 0, "gold glow without unlock rejected");
        }
        /* v2 extension integrity rejections */
        memcpy(buf, orig, SAVE_FILE_SIZE);
        put32_test(buf + SAVE_OFF_FLAGS32, 0x40000000u);   /* unknown high flag bit */
        fix_crc_buf(buf, SAVE_FILE_SIZE);
        game_init(&h); h.coins = 77;
        CHECK(game_import_save(&h, buf, SAVE_FILE_SIZE) == 0, "unknown flags32 bit rejected");
        memcpy(buf, orig, SAVE_FILE_SIZE);
        put16_test(buf + SAVE_OFF_FLAGS32, (uint16_t)(get16_test(buf + SAVE_OFF_FLAGS) ^ 1u));  /* low16 mismatch */
        fix_crc_buf(buf, SAVE_FILE_SIZE);
        game_init(&h); h.coins = 77;
        CHECK(game_import_save(&h, buf, SAVE_FILE_SIZE) == 0, "flags low16 vs flags32 mismatch rejected");
        memcpy(buf, orig, SAVE_FILE_SIZE);
        buf[SAVE_OFF_RESERVED] = 1;
        fix_crc_buf(buf, SAVE_FILE_SIZE);
        game_init(&h); h.coins = 77;
        CHECK(game_import_save(&h, buf, SAVE_FILE_SIZE) == 0, "v2 reserved byte non-zero rejected");
        memcpy(buf, orig, SAVE_FILE_SIZE);
        buf[SAVE_OFF_RUNE_MASK] = 1;   /* rune bit without matching flag / island */
        fix_crc_buf(buf, SAVE_FILE_SIZE);
        game_init(&h); h.coins = 77;
        CHECK(game_import_save(&h, buf, SAVE_FILE_SIZE) == 0, "rune without matching flags rejected");
        memcpy(buf, orig, SAVE_FILE_SIZE);
        buf[SAVE_OFF_AREA] = 1;
        buf[SAVE_OFF_CHAPTER] = 7;   /* area 1 without F_ISLAND_REACHED / chapter 7 in village */
        fix_crc_buf(buf, SAVE_FILE_SIZE);
        game_init(&h); h.coins = 77;
        CHECK(game_import_save(&h, buf, SAVE_FILE_SIZE) == 0, "area 1 without F_ISLAND_REACHED rejected");
        /* undrawable name (★ U+2605) rejected */
        memcpy(buf, orig, SAVE_FILE_SIZE);
        {
            uint32_t crc;
            buf[SAVE_OFF_PNAME] = 0xE2; buf[SAVE_OFF_PNAME + 1] = 0x98; buf[SAVE_OFF_PNAME + 2] = 0x85; /* U+2605 */
            buf[SAVE_OFF_PNAME + 3] = 0;
            crc = game_crc32(buf + 12, SAVE_FILE_SIZE - 12);
            buf[8] = (uint8_t)crc; buf[9] = (uint8_t)(crc >> 8); buf[10] = (uint8_t)(crc >> 16); buf[11] = (uint8_t)(crc >> 24);
            game_init(&h); h.coins = 77;
            CHECK(game_import_save(&h, buf, SAVE_FILE_SIZE) == 0, "undrawable star name rejected");
        }
        /* name without NUL terminator rejected */
        memcpy(buf, orig, SAVE_FILE_SIZE);
        {
            uint32_t crc;
            memset(buf + SAVE_OFF_PNAME, 'A', SAVE_NAME_CAP);
            crc = game_crc32(buf + 12, SAVE_FILE_SIZE - 12);
            buf[8] = (uint8_t)crc; buf[9] = (uint8_t)(crc >> 8); buf[10] = (uint8_t)(crc >> 16); buf[11] = (uint8_t)(crc >> 24);
            game_init(&h); h.coins = 77;
            CHECK(game_import_save(&h, buf, SAVE_FILE_SIZE) == 0, "unterminated name rejected");
        }
        /* placed without owned rejected */
        memcpy(buf, orig, SAVE_FILE_SIZE);
        {
            uint32_t crc;
            buf[SAVE_OFF_FURN_OWNED] = 0x01; buf[SAVE_OFF_FURN_PLACED] = 0x02;
            crc = game_crc32(buf + 12, SAVE_FILE_SIZE - 12);
            buf[8] = (uint8_t)crc; buf[9] = (uint8_t)(crc >> 8); buf[10] = (uint8_t)(crc >> 16); buf[11] = (uint8_t)(crc >> 24);
            game_init(&h); h.coins = 77;
            CHECK(game_import_save(&h, buf, SAVE_FILE_SIZE) == 0, "placed-but-not-owned rejected");
        }
    }
    /* wrong lengths / NULL */
    CHECK(game_import_save(&h, orig, 0) == 0 && game_import_save(&h, orig, 119) == 0 &&
          game_import_save(&h, orig, 121) == 0 && game_import_save(&h, orig, 159) == 0 &&
          game_import_save(&h, orig, 161) == 0, "wrong save lengths rejected (v1 & v2)");
    CHECK(game_import_save(&h, NULL, SAVE_FILE_SIZE) == 0 && game_import_save(NULL, orig, SAVE_FILE_SIZE) == 0,
          "NULL save arguments rejected");
}

/* ======================================================================== */
/*  checks: automatic v1.0.0 (120 B) -> v1.1.0 (160 B) save migration      */
/* ======================================================================== */

static void test_v1_migration(void)
{
    Game g, h;
    uint8_t v2[SAVE_FILE_SIZE], v1[SAVE_V1_SIZE];
    int n, i;

    /* a v1.0.0 player who finished Ch.5 (old free play, chapter value 6) */
    arrival_to_play(&g, 0, 0, 3);
    g.px = 264; g.py = 266; g.coins = 777; g.day_time = 1500;
    g.chapter = 6;    /* v1 CHAPTER_FREE == 6; becomes the new Chapter 6 */
    g.seeds = 3; g.wood = 4; g.berry = 2; g.fish = 9; g.fish_m2 = 2; g.fish_gold = 1;
    g.shards = 3; g.quest_flower = 3; g.quest_fish = 2; g.quest_gather = 3; g.cheer = 100;
    g.flags = F_SOUND | F_HAS_AXE | F_HAS_ROD | F_QF_ACTIVE | F_QF_DONE | F_QS_ACTIVE | F_QS_DONE |
              F_QD_ACTIVE | F_QD_DONE | F_PART_GIVEN | F_LIGHT_LIT | F_GOLD_UNLOCKED | F_QUIZ_DONE | F_ENDING_SEEN;
    g.greet_mask = 0x3FFF; g.met_mask = 0x3FFF;
    for (i = 0; i < CONS_COUNT; i++) g.friendship[i] = (uint8_t)(1 + i % 5);
    g.gather_mask = 0x3F; g.furn_owned = 0x0F; g.furn_placed = 0x0F; g.quiz_idx = 3;
    g.player_color = PC_GOLD;
    n = game_export_save(&g, v2, (int)sizeof(v2));
    CHECK(n == SAVE_FILE_SIZE, "v1 migration fixture builds from a v2 export");
    downgrade_to_v1(v2, v1);
    CHECK(v1[0] == 'P' && v1[1] == 'K' && v1[2] == 'F' && v1[3] == 'R' &&
          v1[4] == 1 && v1[5] == 0 && v1[6] == 120 && v1[7] == 0,
          "downgraded fixture is a real 120-byte PKFR v1.0.0 save");
    {
        int clean = 1;
        for (i = 114; i < 120; i++) if (v1[i] != 0) clean = 0;
        CHECK(clean, "v1 fixture has zeroed reserved bytes");
    }

    game_init(&h);
    game_set_save_available(&h, 1);
    CHECK(game_import_save(&h, v1, SAVE_V1_SIZE) == 1, "v1.0.0 120-byte save imports via automatic migration");
    CHECK(h.save_loaded && h.migrated_v1 == 1, "migration flag + loaded state");
    CHECK(h.chapter == 6 && h.area == 0, "v1 free play (chapter 6) becomes v1.1.0 Chapter 6 in the village");
    CHECK(h.flags == g.flags && (h.flags & F_CH6_STARTED) == 0, "v1 flags carried; Ch.6 not yet started");
    CHECK(h.coins == 777 && h.seeds == 3 && h.wood == 4 && h.berry == 2 && h.fish == 9 &&
          h.fish_m2 == 2 && h.fish_gold == 1 && h.shards == 3 && h.cheer == 100,
          "v1 items / quest counters carried over");
    CHECK(h.greet_mask == 0x3FFF && h.met_mask == 0x3FFF &&
          h.friendship[CONS_TIEUT] == g.friendship[CONS_TIEUT] &&
          h.furn_owned == 0x0F && h.furn_placed == 0x0F && h.player_color == PC_GOLD &&
          strcmp(h.player_name, g.player_name) == 0 && strcmp(h.town_name, g.town_name) == 0,
          "v1 friendships / furniture / names / color carried over");
    CHECK(h.rune_mask == 0 && h.brazier_mask == 0 && h.riddle_mask == 0 && h.fish_m4 == 0 &&
          h.fish_shark == 0 && h.friendship[CONS_SSANG] == 0,
          "v1 save starts with empty expansion fields");

    /* loading it immediately begins Chapter 6 */
    CHECK(game_continue(&h) == 1, "continue from the migrated save");
    CHECK(h.state == ST_PLAY && h.chapter == 6 && (h.flags & F_CH6_STARTED), "migrated save immediately enters Chapter 6");
    CHECK(has_sub(h.chapter_banner, "제6장") && h.bot_mode == BOT_DIALOGUE && h.dlg.active,
          "Ch.6 golden message intro starts automatically");
    CHECK(has_sub(h.dlg.text, "420 등대") || has_sub(h.dlg.text, "황금빛"),
          "Ch.6 intro opens with the 420 lighthouse golden message");
    dlg_go(&h);
    CHECK(!h.dlg.active && (h.flags & F_CH6_MESSAGE) && h.bot_mode == BOT_HUD,
          "migrated save decodes the golden message");
    talk_to(&h, CONS_PIEUP);
    CHECK(h.dlg.active && h.dlg.action == DLG_CH6_BOAT, "migrated save: ㅍ offers the boat in Ch.6");
    dlg_choose_touch(&h, 0);
    idle(&h, BOAT_CUTSCENE_FRAMES + 2);
    CHECK(h.area == 1 && h.chapter == 7 && (h.flags & F_ISLAND_REACHED), "migrated save reaches 비밀 섬 (Ch.7)");

    /* re-export after migration is a valid v2 save, no longer marked migrated */
    {
        uint8_t out[SAVE_FILE_SIZE];
        Game k;
        int m = game_export_save(&h, out, (int)sizeof(out));
        CHECK(m == SAVE_FILE_SIZE && out[4] == 2 && out[5] == 0 && out[6] == 160 && out[7] == 0,
              "migrated state re-exports as v2 (160 bytes)");
        game_init(&k);
        game_set_save_available(&k, 1);
        CHECK(game_import_save(&k, out, m) == 1 && k.migrated_v1 == 0 && k.area == 1 && k.chapter == 7,
              "re-exported v2 save imports cleanly");
    }

    /* v1 chapters 1..5 are preserved verbatim */
    {
        static const int chs[5] = { 1, 2, 3, 4, 5 };
        int ci;
        for (ci = 0; ci < 5; ci++) {
            Game t;
            uint8_t t2[SAVE_FILE_SIZE], t1[SAVE_V1_SIZE];
            arrival_to_play(&t, 0, 0, 0);
            t.chapter = chs[ci];
            t.flags = F_SOUND | F_HAS_AXE | F_HAS_ROD;
            t.coins = (uint32_t)(100 + chs[ci]);
            game_export_save(&t, t2, (int)sizeof(t2));
            downgrade_to_v1(t2, t1);
            game_init(&h);
            game_set_save_available(&h, 1);
            CHECK(game_import_save(&h, t1, SAVE_V1_SIZE) == 1 && h.chapter == chs[ci] && h.area == 0,
                  "v1 chapter 1..5 preserved by migration");
        }
    }

    /* v1 corruptions still rejected (migration path validates everything) */
    {
        uint8_t bad[SAVE_V1_SIZE];
        uint8_t padded[SAVE_FILE_SIZE];
        memcpy(bad, v1, SAVE_V1_SIZE);
        bad[40] ^= 0x55;
        game_init(&h); h.coins = 77;
        CHECK(game_import_save(&h, bad, SAVE_V1_SIZE) == 0 && h.coins == 77, "v1 bad CRC rejected");
        memcpy(bad, v1, SAVE_V1_SIZE);
        bad[4] = 2; bad[5] = 0; fix_crc_buf(bad, SAVE_V1_SIZE);
        game_init(&h); h.coins = 77;
        CHECK(game_import_save(&h, bad, SAVE_V1_SIZE) == 0, "v1 header claiming version 2 rejected");
        memcpy(bad, v1, SAVE_V1_SIZE);
        bad[SAVE_OFF_RESERVED_V1] = 1; fix_crc_buf(bad, SAVE_V1_SIZE);
        game_init(&h); h.coins = 77;
        CHECK(game_import_save(&h, bad, SAVE_V1_SIZE) == 0, "v1 reserved byte non-zero rejected");
        memcpy(bad, v1, SAVE_V1_SIZE);
        bad[SAVE_OFF_CHAPTER] = 7; fix_crc_buf(bad, SAVE_V1_SIZE);
        game_init(&h); h.coins = 77;
        CHECK(game_import_save(&h, bad, SAVE_V1_SIZE) == 0, "v1 chapter 7 rejected");
        memcpy(bad, v1, SAVE_V1_SIZE);
        bad[SAVE_OFF_FLAGS] = 0xFF; bad[SAVE_OFF_FLAGS + 1] = 0xFF; fix_crc_buf(bad, SAVE_V1_SIZE);
        game_init(&h); h.coins = 77;
        CHECK(game_import_save(&h, bad, SAVE_V1_SIZE) == 0, "v1 contradictory all-flags (part given+has) rejected");
        memcpy(padded, v1, SAVE_V1_SIZE);
        memset(padded + SAVE_V1_SIZE, 0, SAVE_FILE_SIZE - SAVE_V1_SIZE);
        game_init(&h);
        CHECK(game_import_save(&h, padded, SAVE_FILE_SIZE) == 0, "160-byte buffer with v1 header rejected");
    }

    /* a save made mid-true-ending resumes the true ending scene on continue */
    {
        Game q, r;
        uint8_t qb[SAVE_FILE_SIZE];
        arrival_to_play(&q, 0, 0, 0);
        q.area = 1; q.chapter = 8;
        q.flags |= F_ISLAND_REACHED | F_RUNE_RIDDLE | F_RUNE_FISH | F_RUNE_BRAZIER |
                   F_SSANG_AWAKENED | F_CH8_STARTED | F_SHRINE_DONE;
        q.rune_mask = 7; q.brazier_mask = 7; q.riddle_mask = 3;
        q.px = 11 * 16 + 8; q.py = 5 * 16 + 12;
        CHECK(game_export_save(&q, qb, (int)sizeof(qb)) == SAVE_FILE_SIZE, "mid-true-ending save exports");
        game_init(&r);
        game_set_save_available(&r, 1);
        CHECK(game_import_save(&r, qb, SAVE_FILE_SIZE) == 1 && game_continue(&r) == 1 &&
              r.bot_mode == BOT_TRUE_ENDING && r.chapter == 8, "reloading a mid-true-ending save resumes the fireworks scene");
    }
}

/* ======================================================================== */
/*  checks: v1.1.1 hotfix — secret-island NPC coordinates                  */
/* ======================================================================== */

static void test_island_npc_tiles(void)
{
    Game g;
    int i, c;
    static uint8_t reach[WORLD_H][WORLD_W];
    /* every active island Pickle and the exact tile it must stand on */
    static const struct { int cons; int chapter; int tx, ty; } want[5] = {
        { CONS_JIEUT, 7,  8,  6 },   /* ㅈ 지읒이 */
        { CONS_BIEUP, 7, 14,  6 },   /* ㅂ 비읍이 — v1.1.1 hotfix: was (0,0) in the ocean */
        { CONS_TIEUT, 7, 12, 12 },   /* ㅌ 트래버 (Ch.7) */
        { CONS_PIEUP, 7, 10, 14 },   /* ㅍ 피읖이 */
        { CONS_SSANG, 8, 13,  5 }    /* ㅃ 빠밤이 */
    };
    static const int ddx[4] = { 1, -1, 0, 0 };
    static const int ddy[4] = { 0, 0, 1, -1 };

    game_init(&g);
    g.area = 1; g.chapter = 7;
    g.flags |= F_ENDING_SEEN | F_CH6_STARTED | F_CH6_MESSAGE | F_ISLAND_REACHED;

    /* flood fill walkable island tiles from the arrival dock tile (11,15) */
    memset(reach, 0, sizeof(reach));
    {
        int qx[WORLD_W * WORLD_H], qy[WORLD_W * WORLD_H], qh = 0, qt = 0;
        reach[15][11] = 1; qx[qt] = 11; qy[qt] = 15; qt++;
        while (qh < qt) {
            int x = qx[qh], y = qy[qh];
            qh++;
            for (i = 0; i < 4; i++) {
                int nx = x + ddx[i], ny = y + ddy[i];
                if (nx < 0 || ny < 0 || nx >= WORLD_W || ny >= WORLD_H) continue;
                if (reach[ny][nx] || !map_walkable(&g, nx, ny)) continue;
                reach[ny][nx] = 1;
                qx[qt] = nx; qy[qt] = ny; qt++;
            }
        }
    }
    CHECK(map_char_cur(&g, 11, 15) == '=' && reach[15][11], "island dock (11,15) is walkable and is the BFS start");

    for (i = 0; i < 5; i++) {
        int wx = 0, wy = 0, hop = 0, tx, ty;
        g.chapter = want[i].chapter;
        if (want[i].cons == CONS_SSANG) {
            g.flags &= ~F_SSANG_AWAKENED;
            CHECK(!npc_active(&g, CONS_SSANG), "ㅃ sleeps (not active) before awakening");
            g.flags |= F_SSANG_AWAKENED;
        }
        CHECK(npc_active(&g, want[i].cons), "island Pickle is active");
        npc_pos(&g, want[i].cons, &wx, &wy, &hop);
        tx = (wx - 8) / 16; ty = (wy - 12) / 16;
        CHECK(wx == want[i].tx * 16 + 8 && wy == want[i].ty * 16 + 12, "island Pickle stands on the expected tile (regression pin)");
        CHECK(tx >= 1 && ty >= 1 && tx < WORLD_W - 1 && ty < WORLD_H - 1, "island Pickle is not in the ocean corner / map edge");
        CHECK(map_char_cur(&g, tx, ty) != '~' && map_tile_kind_cur(&g, tx, ty) != T_WATER,
              "island Pickle tile is not ocean water");
        CHECK(map_walkable(&g, tx, ty), "island Pickle stands on a walkable tile");
        CHECK(reach[ty][tx], "island Pickle is reachable on foot from the dock");
    }

    /* Ch.8: ㅌ 트래버 moves to the shrine path (11,7) */
    g.chapter = 8;
    {
        int wx = 0, wy = 0, hop = 0;
        npc_pos(&g, CONS_TIEUT, &wx, &wy, &hop);
        CHECK(wx == 11 * 16 + 8 && wy == 7 * 16 + 12, "Ch.8 ㅌ 트래버 stands by the shrine path (11,7)");
        CHECK(map_walkable(&g, 11, 7) && reach[7][11], "Ch.8 ㅌ 트래버 tile is walkable and reachable");
    }

    /* ㅎ 히읗이 is a village-only Pickle: never active on the island and
     * never parked at the old bogus ocean tile */
    CHECK(!npc_active(&g, CONS_HIEUH), "ㅎ 히읗이 is not an island Pickle");
    {
        int wx = 0, wy = 0, hop = 0;
        npc_pos(&g, CONS_HIEUH, &wx, &wy, &hop);
        CHECK(wx == -200 && wy == -200, "ㅎ 히읗이 is off-screen on the island (not in the ocean)");
    }
    for (c = 0; c < CONS_TOTAL; c++) {
        int wx = 0, wy = 0, hop = 0;
        if (c == CONS_JIEUT || c == CONS_BIEUP || c == CONS_TIEUT || c == CONS_PIEUP || c == CONS_SSANG) continue;
        CHECK(!npc_active(&g, c), "non-island Pickle inactive on the island");
        npc_pos(&g, c, &wx, &wy, &hop);
        CHECK(wx == -200 && wy == -200, "inactive Pickle is off-screen on the island");
    }

    /* standing on the walkable tile right below ㅂ (14,7) reaches its riddle */
    {
        Game h;
        int arg = -1, act;
        game_init(&h);
        h.state = ST_PLAY; h.bot_mode = BOT_HUD;
        h.area = 1; h.chapter = 7;
        h.flags |= F_ISLAND_REACHED;
        h.px = 14 * 16 + 8; h.py = 7 * 16 + 12;
        h.cam_x_q8 = h.px << 8; h.camera_snap = 1;
        CHECK(map_walkable(&h, 14, 7), "tile below ㅂ (14,7) is walkable");
        act = game_get_action(&h, &arg);
        CHECK(act == ACT_TALK && arg == CONS_BIEUP, "standing below ㅂ offers ACT_TALK for ㅂ 비읍이");
        game_talk_to(&h, CONS_BIEUP);
        CHECK(h.dlg.active && h.dlg.speaker == CONS_BIEUP, "ㅂ 비읍이 talks on the island from its real tile");
    }
}

/* ======================================================================== */
/*  checks: render smoke (all screens / phases / modes)                    */
/* ======================================================================== */

static void test_render_smoke(void)
{
    Game g;
    int i;
    static uint16_t a[SCREEN_W * SCREEN_H], b[SCREEN_W * SCREEN_H];

    /* title */
    game_init(&g);
    game_set_save_available(&g, 1);
    g.frames = 40;
    game_render_top(&g, top_fb); game_render_bottom(&g, bot_fb);
    CHECK(render_nonuniform(top_fb) > 3000 && render_nonuniform(bot_fb) > 3000, "title screens render rich content");
    /* gold title */
    g.flags |= F_GOLD_UNLOCKED | F_GOLD_GLOW;
    game_render_top(&g, a);
    CHECK(render_diff(a, top_fb) > 500, "golden 420 title changes the artwork");

    /* arrival backdrop */
    game_new_game(&g);
    g.frames = 30; g.arrival_frames = 30;
    game_render_top(&g, top_fb); game_render_bottom(&g, bot_fb);
    CHECK(render_nonuniform(top_fb) > 3000 && render_nonuniform(bot_fb) > 1000, "arrival bus scene renders");

    /* world: day / sunset / night differ through the tint */
    arrival_to_play(&g, 0, 0, 0);
    tp(&g, 11, 10);
    g.day_time = 600;
    idle(&g, 3);
    game_render_top(&g, top_fb);
    CHECK(render_nonuniform(top_fb) > 5000, "day world renders rich content");
    CHECK(top_fb[128] != top_fb[128 + 180 * SCREEN_W], "sky above the rolling horizon differs from the ground");
    memcpy(a, top_fb, sizeof(a));
    /* rolling-log horizon: ground silhouette is arched (center higher than edges) */
    {
        int x, y, top_edge[2] = { -1, -1 };
        int xs[2] = { 128, 4 };
        for (i = 0; i < 2; i++) {
            x = xs[i];
            for (y = 0; y < SCREEN_H; y++) {
                uint16_t c = top_fb[y * SCREEN_W + x];
                int r = (c & 31) * 255 / 31, gg = ((c >> 5) & 31) * 255 / 31, bl = ((c >> 10) & 31) * 255 / 31;
                /* ground pixels are green-ish: g > b */
                if (gg > bl && gg > r - 40) { top_edge[i] = y; break; }
            }
        }
        CHECK(top_edge[0] >= 8 && top_edge[0] < 70, "rolling-log world content rises near the top centre (trees pop over the horizon)");
        CHECK(top_edge[1] > top_edge[0] + 10, "rolling-log horizon arches down toward the screen edge");
        {
            uint16_t sky = top_fb[2 * SCREEN_W + 128];
            int sr = (sky & 31), sg = ((sky >> 5) & 31), sb = ((sky >> 10) & 31);
            CHECK(sb > sg && sg > sr, "blue daytime sky is visible above the arched horizon");
        }
    }
    g.day_time = DAY_SUNSET + 40;
    step(&g, 0, 0, 0, 0, 0, 0);
    game_render_top(&g, top_fb);
    CHECK(render_diff(a, top_fb) > 3000, "sunset tint changes the world");
    memcpy(b, top_fb, sizeof(b));
    g.day_time = DAY_NIGHT + 100;
    step(&g, 0, 0, 0, 0, 0, 0);
    game_render_top(&g, top_fb);
    CHECK(render_diff(b, top_fb) > 3000, "night tint changes the world");
    /* all bottom modes render */
    g.bot_mode = BOT_BAG; game_render_bottom(&g, bot_fb); CHECK(render_nonuniform(bot_fb) > 1500, "bag screen renders");
    g.bot_mode = BOT_DEX; game_render_bottom(&g, bot_fb); CHECK(render_nonuniform(bot_fb) > 1500, "dex screen renders");
    g.bot_mode = BOT_HOUSE; game_render_bottom(&g, bot_fb); CHECK(render_nonuniform(bot_fb) > 1500, "house screen renders");
    g.bot_mode = BOT_FISH; g.fish_phase = 1; g.fish_bar = 50; g.fish_zone = 50; g.fish_zone_w = 13;
    game_render_bottom(&g, bot_fb); CHECK(render_nonuniform(bot_fb) > 1500, "fishing screen renders");
    g.fish_phase = 2; g.fish_kind = 2;
    game_render_bottom(&g, bot_fb); CHECK(render_nonuniform(bot_fb) > 1500, "fishing result screen renders");
    g.bot_mode = BOT_CREDITS; g.credits_timer = 200;
    game_render_bottom(&g, bot_fb); CHECK(render_nonuniform(bot_fb) > 1000, "credits screen renders");
    g.bot_mode = BOT_PICKER; g.picker_for = 0;
    game_render_bottom(&g, bot_fb); CHECK(render_nonuniform(bot_fb) > 1500, "picker screen renders");
    g.bot_mode = BOT_HUD;
    game_render_bottom(&g, bot_fb); CHECK(render_nonuniform(bot_fb) > 2500, "HUD screen renders");
    /* animations: frames move the world */
    {
        static uint16_t c1[SCREEN_W * SCREEN_H], c2[SCREEN_W * SCREEN_H];
        tp(&g, 11, 10);
        g.day_time = 600;
        g.frames = 10; game_render_top(&g, c1);
        g.frames = 60; game_render_top(&g, c2);
        CHECK(render_diff(c1, c2) > 200, "world animation (water/sway/blink/bob) changes frames");
    }
    /* v1.1.0 expansion screens: island world, boat cutscene, true ending */
    arrival_to_play(&g, 0, 0, 0);
    g.area = 1; g.chapter = 7; g.flags |= F_ISLAND_REACHED;
    g.px = 11 * 16 + 8; g.py = 15 * 16 + 12; g.cam_x_q8 = g.px << 8; g.camera_snap = 1;
    g.day_time = 900;
    idle(&g, 3);
    game_render_top(&g, top_fb); game_render_bottom(&g, bot_fb);
    CHECK(render_nonuniform(top_fb) > 5000 && render_nonuniform(bot_fb) > 2500, "island world renders rich");
    g.bot_mode = BOT_BOAT; g.boat_dir = 0; g.boat_frames = 90;
    game_render_top(&g, top_fb); game_render_bottom(&g, bot_fb);
    CHECK(render_nonuniform(top_fb) > 5000 && render_nonuniform(bot_fb) > 1500, "boat cutscene renders rich");
    g.bot_mode = BOT_TRUE_ENDING; g.true_end_frames = 60;
    g.flags |= F_SSANG_AWAKENED | F_CH8_STARTED | F_SHRINE_DONE | F_TRUE_ENDING | F_ISLAND_FREE;
    game_render_top(&g, top_fb); game_render_bottom(&g, bot_fb);
    CHECK(render_nonuniform(top_fb) > 5000 && render_nonuniform(bot_fb) > 2500, "true ending scene renders rich");
    g.bot_mode = BOT_DEX; g.dex_sel = CONS_SSANG; g.met_mask = 0x3FFF;
    game_render_bottom(&g, bot_fb);
    CHECK(render_nonuniform(bot_fb) > 1500, "dex legendary ㅃ footer renders");
}

static uint16_t get16_test(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static void put16_test(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)(v >> 8); }
static void put32_test(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF); p[3] = (uint8_t)((v >> 24) & 0xFF);
}
static void fix_crc_buf(uint8_t *buf, int size)
{
    uint32_t crc = game_crc32(buf + 12, size - 12);
    buf[8] = (uint8_t)crc; buf[9] = (uint8_t)(crc >> 8);
    buf[10] = (uint8_t)(crc >> 16); buf[11] = (uint8_t)(crc >> 24);
}
/* turn a v2 160-byte save into the exact 120-byte v1.0.0 layout:
 * common bytes 0..113 are identical, reserved 114..119 zeroed, header v1. */
static void downgrade_to_v1(const uint8_t *v2, uint8_t *v1)
{
    memcpy(v1, v2, SAVE_V1_SIZE);
    memset(v1 + SAVE_OFF_RESERVED_V1, 0, 6);
    v1[4] = 1; v1[5] = 0;
    v1[6] = (uint8_t)(SAVE_V1_SIZE & 0xFF); v1[7] = 0;
    fix_crc_buf(v1, SAVE_V1_SIZE);
}
static uint32_t rng_after(uint32_t x)
{
    if (x == 0) x = 0x4200C0DEu;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return x;
}
/* find an rng seed whose next value % 100 falls in [lo, hi] */
static uint32_t find_seed(int lo, int hi)
{
    uint32_t x;
    for (x = 1; x < 500000u; x++) {
        int r = (int)(rng_after(x) % 100u);
        if (r >= lo && r <= hi) return x;
    }
    return 1;
}

/* ======================================================================== */
/*  fuzz                                                                   */
/* ======================================================================== */

static uint32_t frand(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    *s = x;
    return x;
}

static int fuzz_invariants(const Game *g)
{
    if (g->px < 0 || g->px >= WORLD_PX_W || g->py < 0 || g->py >= WORLD_PX_H) return 0;
    if (g->coins > (uint32_t)COINS_MAX) return 0;
    if (g->seeds > CAP_ITEMS || g->wood > CAP_ITEMS || g->berry > CAP_ITEMS) return 0;
    if (g->fish > CAP_ITEMS || g->fish_m2 > g->fish || g->fish_gold > g->fish) return 0;
    if (g->shards > CAP_SHARDS) return 0;
    if (g->quest_flower > BED_COUNT || g->quest_fish > 2 || g->quest_gather > 3) return 0;
    if (g->cheer > CHEER_MAX || g->cheer < 0) return 0;
    if (g->chapter < 1 || g->chapter > CHAPTER_MAX) return 0;
    if (g->day_time < 0 || g->day_time >= DAY_CYCLE) return 0;
    if (g->part_n < 0 || g->part_n > PART_MAX) return 0;
    if (g->bot_mode < 0 || g->bot_mode >= BOT_COUNT) return 0;
    if (g->dlg.nchoice < 0 || g->dlg.nchoice > DLG_MAX_CHOICE) return 0;
    if (g->dlg.shown < 0 || g->dlg.shown > g->dlg.text_len + 2) return 0;
    if (g->gather_mask & ~0x3F) return 0;
    if (g->furn_owned & ~0x0F) return 0;
    if (g->furn_placed & ~g->furn_owned) return 0;
    /* v1.1.0 expansion invariants */
    if (g->area < 0 || g->area > 1) return 0;
    if (g->rune_mask < 0 || (g->rune_mask & ~7)) return 0;
    if (g->brazier_mask < 0 || (g->brazier_mask & ~7)) return 0;
    if (g->riddle_mask < 0 || (g->riddle_mask & ~3)) return 0;
    if (g->fish_m4 < 0 || g->fish_shark < 0 || g->fish_m4 > g->fish || g->fish_shark > g->fish) return 0;
    if (g->fish_m4 > CAP_ITEMS || g->fish_shark > CAP_ITEMS) return 0;
    if (g->flags & ~F_ALL_BITS) return 0;
    if (g->area == 1 && g->chapter < 7) return 0;
    if (g->flags & F_SSANG_AWAKENED) { if ((g->flags & F_ISLAND_REACHED) == 0) return 0; }
    if (g->flags & F_ISLAND_FREE) { if ((g->flags & F_TRUE_ENDING) == 0) return 0; }
    return 1;
}

static int fuzz_run(int frames)
{
    Game g;
    uint32_t rs = 0x9E3779B9u;
    int i, bad = 0;
    uint8_t buf[SAVE_FILE_SIZE];
    int writes = 0;

    /* phase 1: random inputs from the title (also exercises the arrival cutscene) */
    game_init(&g);
    game_set_save_available(&g, 1);
    g.rng = 0xC0FFEE11u;
    for (i = 0; i < frames / 4; i++) {
        uint32_t r = frand(&rs);
        uint16_t down = 0, held = (uint16_t)(frand(&rs) & 0x0FFF);
        int touch = 0, tdown = 0, tx = 0, ty = 0;
        if ((r & 3) == 0) down |= (uint16_t)(1u << ((r >> 3) & 11));
        if ((r >> 16) & 3) held &= (uint16_t)~(GK_L | GK_R | GK_X | GK_Y);
        if ((frand(&rs) % 11) == 0) { touch = 1; tdown = 1; tx = (int)(frand(&rs) % VIEW_W); ty = (int)(frand(&rs) % VIEW_H); }
        step(&g, down, held, touch, tdown, tx, ty);
        if (!fuzz_invariants(&g)) { bad++; break; }
        writes += g.save_request;
    }
    /* phase 2: random inputs deep inside the village world */
    arrival_to_play(&g, 0, 0, 0);
    g.rng = 0xACE1FACEu;
    for (i = 0; i < frames / 2; i++) {
        uint32_t r = frand(&rs);
        uint16_t down = 0, held = (uint16_t)(frand(&rs) & 0x0FFF);
        int touch = 0, tdown = 0, tx = 0, ty = 0;
        if ((r & 7) == 0) down |= (uint16_t)(1u << ((r >> 3) & 11));
        if ((r >> 16) & 1) held &= (uint16_t)~(GK_L | GK_R | GK_X | GK_Y);
        if ((frand(&rs) % 17) == 0) { touch = 1; tdown = 1; tx = (int)(frand(&rs) % VIEW_W); ty = (int)(frand(&rs) % VIEW_H); }
        step(&g, down, held, touch, tdown, tx, ty);
        if (!fuzz_invariants(&g)) { bad++; printf("fuzz invariant broken at frame %d (state %d mode %d chapter %d)\n", i, g.state, g.bot_mode, g.chapter); break; }
        if ((i % 500) == 0) {
            int n = game_export_save(&g, buf, (int)sizeof(buf));
            Game h;
            if (n != SAVE_FILE_SIZE) { bad++; break; }
            game_init(&h);
            game_set_save_available(&h, 1);
            if (game_import_save(&h, buf, n) != 1) { bad++; printf("fuzz: save failed to re-import at frame %d\n", i); break; }
            {
                uint8_t buf2[SAVE_FILE_SIZE];
                int m = game_export_save(&h, buf2, (int)sizeof(buf2));
                if (m != SAVE_FILE_SIZE || memcmp(buf, buf2, SAVE_FILE_SIZE) != 0) { bad++; printf("fuzz: re-export mismatch at frame %d\n", i); break; }
            }
        }
    }
    /* phase 3: random inputs on the secret island in true-ending free play */
    {
        Game isl;
        int cnt = frames - frames / 4 - frames / 2;
        arrival_to_play(&isl, 0, 0, 0);
        isl.area = 1; isl.chapter = CHAPTER_FREE;
        isl.px = 11 * 16 + 8; isl.py = 15 * 16 + 12;
        isl.cam_x_q8 = isl.px << 8; isl.camera_snap = 1;
        isl.flags |= F_ENDING_SEEN | F_CH6_STARTED | F_CH6_MESSAGE | F_BOAT_READY | F_ISLAND_REACHED |
                     F_RUNE_RIDDLE | F_RUNE_FISH | F_RUNE_BRAZIER | F_SSANG_AWAKENED | F_CH8_STARTED |
                     F_SHRINE_DONE | F_TRUE_ENDING | F_ISLAND_FREE | F_LIGHT_LIT | F_QUIZ_DONE;
        isl.rune_mask = 7; isl.brazier_mask = 7; isl.riddle_mask = 3;
        isl.fish = 5; isl.fish_m4 = 2; isl.fish_shark = 1;
        isl.friendship[CONS_SSANG] = 2;
        isl.rng = 0x5EED1234u;
        for (i = 0; i < cnt; i++) {
            uint32_t r = frand(&rs);
            uint16_t down = 0, held = (uint16_t)(frand(&rs) & 0x0FFF);
            int touch = 0, tdown = 0, tx = 0, ty = 0;
            if ((r & 7) == 0) down |= (uint16_t)(1u << ((r >> 3) & 11));
            if ((r >> 16) & 1) held &= (uint16_t)~(GK_L | GK_R | GK_X | GK_Y);
            if ((frand(&rs) % 17) == 0) { touch = 1; tdown = 1; tx = (int)(frand(&rs) % VIEW_W); ty = (int)(frand(&rs) % VIEW_H); }
            step(&isl, down, held, touch, tdown, tx, ty);
            if (!fuzz_invariants(&isl)) {
                bad++;
                printf("fuzz island invariant broken at frame %d (state %d mode %d chapter %d area %d)\n", i, isl.state, isl.bot_mode, isl.chapter, isl.area);
                break;
            }
            if ((i % 500) == 0) {
                int n = game_export_save(&isl, buf, (int)sizeof(buf));
                Game h2;
                if (n != SAVE_FILE_SIZE) { bad++; printf("fuzz island: export size bad at %d\n", i); break; }
                game_init(&h2);
                game_set_save_available(&h2, 1);
                if (game_import_save(&h2, buf, n) != 1) { bad++; printf("fuzz island: save failed to re-import at frame %d (area %d ch %d flags %08x)\n", i, isl.area, isl.chapter, isl.flags); break; }
                {
                    uint8_t buf2[SAVE_FILE_SIZE];
                    int m = game_export_save(&h2, buf2, (int)sizeof(buf2));
                    if (m != SAVE_FILE_SIZE || memcmp(buf, buf2, SAVE_FILE_SIZE) != 0) { bad++; printf("fuzz island: re-export mismatch at frame %d\n", i); break; }
                }
            }
        }
    }
    CHECK(bad == 0, "fuzz: invariants hold for every random frame");
    printf("fuzz %d frames ok (save requests seen: %d)\n", frames, writes);
    return bad;
}

/* ======================================================================== */
/*  shots                                                                  */
/* ======================================================================== */

static void make_shots(void)
{
    Game g;
    int i;
    g_shot_no = 0;

    /* 01 title */
    game_init(&g);
    game_set_save_available(&g, 1);
    g.frames = 40;
    shot(&g, "title");

    /* 02 arrival bus scene */
    game_init(&g);
    game_set_save_available(&g, 1);
    g.rng = 0x1234567u;
    tap_rect(&g, TI_NEW_X, TI_NEW_Y, TI_NEW_W, TI_NEW_H);
    idle(&g, 40);
    dlg_go(&g);   /* name question with quick choices */
    idle(&g, 4);
    shot(&g, "arrival_bus");

    /* 03 plaza with Pickles (day) */
    arrival_to_play(&g, 0, 0, 0);
    g.day_time = 700;
    tppx(&g, 11 * 16 + 12, 10 * 16 + 14);
    idle(&g, 20);
    shot(&g, "plaza_pickles");

    /* 04 dialogue portrait (라임 in the garden) */
    arrival_to_play(&g, 0, 0, 1);
    g.chapter = 2;
    g.flags |= F_HAS_AXE | F_HAS_ROD;
    g.seeds = 3;
    g.day_time = 1400;
    g.flower_state[0] = 2; g.flower_state[1] = 2; g.flower_state[2] = 2;
    for (i = 0; i < BED_COUNT; i++) g.flower_timer[i] = 0;
    tp_npc(&g, CONS_RIEUL);
    press_a(&g);
    dlg_go(&g);   /* stop at the 라임 choice page */
    idle(&g, 4);
    shot(&g, "dialogue_portrait");

    /* 05 fishing minigame (bite + timing bar) */
    arrival_to_play(&g, 0, 0, 0);
    g.chapter = 2;
    g.flags |= F_HAS_AXE | F_HAS_ROD | F_QS_ACTIVE;
    g.seeds = 3;
    g.day_time = 1500;
    tp(&g, 7, 11);
    press_a(&g);
    g.fish_wait = 3;
    for (i = 0; i < 20 && g.fish_phase == 0; i++) step(&g, 0, 0, 0, 0, 0, 0);
    g.fish_bar = g.fish_zone - 2;
    step(&g, 0, 0, 0, 0, 0, 0);
    shot(&g, "fishing_minigame");

    /* 06 night 420 lighthouse with beam + golden 420 glow */
    arrival_to_play(&g, 0, 0, 3);   /* 황금 420 hat */
    g.chapter = 4;
    g.flags |= F_HAS_AXE | F_HAS_ROD | F_LIGHT_LIT | F_GOLD_UNLOCKED | F_GOLD_GLOW | F_QUIZ_DONE;
    g.shards = 3; g.cheer = 80; g.coins = 420;
    g.day_time = DAY_NIGHT + 40;
    tppx(&g, 192, 66);
    for (i = 0; i < 30; i++) step(&g, 0, 0, 0, 0, 0, 0);
    shot(&g, "night_420_lighthouse");

    /* 07 festival finale at night */
    arrival_to_play(&g, 0, 0, 1);
    g.chapter = 4;
    g.flags |= F_HAS_AXE | F_HAS_ROD | F_LIGHT_LIT | F_QUIZ_DONE;
    g.greet_mask = 0x003F;
    g.friendship[0] = 3; g.friendship[11] = 5; g.friendship[7] = 4; g.friendship[3] = 4;
    g.shards = 3; g.cheer = 100; g.coins = 240;
    g.chapter = 5;
    g.festival_frames = 300;
    g.fest_mask = 0x2AAA;
    g.day_time = DAY_NIGHT + 200;
    for (i = 0; i < CONS_COUNT; i++) g.met_mask |= (uint16_t)(1u << i);
    tppx(&g, 200, 228);
    for (i = 0; i < 45; i++) step(&g, 0, 0, 0, 0, 0, 0);
    g.chapter_banner_frames = 0; g.toast_frames = 0;
    /* paint a few colorful starlight fireworks in the festival sky */
    {
        static const int fxs[3] = { 150, 226, 192 };
        static const int fys[3] = { 162, 158, 172 };
        static const uint8_t fcols[3][3] = { { 255, 214, 90 }, { 255, 150, 220 }, { 140, 230, 255 } };
        static const int8_t dvx[8] = { 2, 1, -1, -2, -2, -1, 1, 2 };
        static const int8_t dvy[8] = { -1, -2, -2, -1, 1, 2, 2, 1 };
        int b, k;
        for (b = 0; b < 3; b++) {
            for (k = 0; k < 8; k++) {
                uint16_t col = RGB8(fcols[b][0], fcols[b][1], fcols[b][2]);
                if (k & 1) col = RGB8(255, 250, 220);
                game_add_particle(&g, fxs[b] + dvx[k] * 2, fys[b] + dvy[k], dvx[k], dvy[k], 40 + k * 2, col, 1);
            }
        }
    }
    shot(&g, "festival_ending");

    /* 08 citizen dex (cleaner name/role spacing + awakened ㅃ chip) */
    arrival_to_play(&g, 0, 0, 0);
    g.met_mask = 0x3FFF;
    g.flags |= F_SSANG_AWAKENED;
    for (i = 0; i < CONS_COUNT; i++) g.friendship[i] = (uint8_t)(1 + (i % 4));
    g.friendship[CONS_TIEUT] = 5; g.friendship[CONS_IEUNG] = 4;
    g.friendship[CONS_SSANG] = 4;
    g.bot_mode = BOT_DEX;
    g.dex_sel = 11;   /* 트래버 */
    shot(&g, "citizen_dex");

    /* 09 house interior with all 4 furniture placed */
    arrival_to_play(&g, 0, 0, 2);
    g.coins = 123;
    g.furn_owned = 0x0F;
    g.furn_placed = 0x0F;
    g.bot_mode = BOT_HOUSE;
    g.house_sel = 2;
    tp(&g, 4, 8);
    idle(&g, 20);
    shot(&g, "house_interior");

    /* 10 ending credits (v1.1.0 lines, nothing clipped at the bottom) */
    g.chapter = 5;
    g.day_time = DAY_NIGHT + 300;
    g.flags |= F_LIGHT_LIT | F_GOLD_GLOW | F_GOLD_UNLOCKED;
    g.bot_mode = BOT_CREDITS;
    g.credits_timer = 10;
    g.frames = 200;
    for (i = 0; i < CONS_COUNT; i++) g.fest_mask |= (1 << i);
    tppx(&g, 200, 226);
    g.chapter_banner_frames = 0; g.toast_frames = 0;
    shot(&g, "credits");

    /* 11 boat voyage cutscene (Ch.6 moonlit rolling-log waves) */
    arrival_to_play(&g, 0, 0, 1);
    g.chapter = 6;
    g.area = 0;
    g.flags |= F_HAS_AXE | F_HAS_ROD | F_LIGHT_LIT | F_GOLD_UNLOCKED | F_QUIZ_DONE |
               F_ENDING_SEEN | F_CH6_STARTED | F_CH6_MESSAGE;
    g.bot_mode = BOT_BOAT;
    g.boat_dir = 0;
    g.boat_frames = 150;
    g.day_time = DAY_NIGHT + 60;
    g.frames = 240;
    g.chapter_banner_frames = 0; g.toast_frames = 0; g.dlg.active = 0;
    shot(&g, "boat_voyage");

    /* 12 secret island (420 아일랜드) — turquoise sea, sandy beach, shrine ruins */
    arrival_to_play(&g, 0, 0, 1);
    g.area = 1;
    g.chapter = 7;
    g.flags |= F_HAS_AXE | F_HAS_ROD | F_LIGHT_LIT | F_GOLD_UNLOCKED | F_QUIZ_DONE |
               F_ENDING_SEEN | F_CH6_STARTED | F_CH6_MESSAGE | F_BOAT_READY | F_ISLAND_REACHED |
               F_RUNE_RIDDLE;
    g.rune_mask = 1; g.riddle_mask = 3; g.brazier_mask = 1;
    g.fish = 4; g.fish_m4 = 1;
    g.day_time = 760;
    tppx(&g, 12 * 16 + 8, 14 * 16 + 12);
    idle(&g, 18);
    g.chapter_banner_frames = 0; g.toast_frames = 0;
    shot(&g, "secret_island");

    /* 13 shrine awakening — ㅃ 빠밤이 dialogue portrait + glowing island shrine at night */
    arrival_to_play(&g, 0, 0, 3);
    g.area = 1;
    g.chapter = 8;
    g.flags |= F_HAS_AXE | F_HAS_ROD | F_LIGHT_LIT | F_GOLD_UNLOCKED | F_QUIZ_DONE |
               F_ENDING_SEEN | F_CH6_STARTED | F_CH6_MESSAGE | F_BOAT_READY | F_ISLAND_REACHED |
               F_RUNE_RIDDLE | F_RUNE_FISH | F_RUNE_BRAZIER | F_SSANG_AWAKENED | F_CH8_STARTED;
    g.rune_mask = 7; g.brazier_mask = 7; g.riddle_mask = 3;
    g.fish = 6; g.fish_m4 = 2; g.fish_shark = 2;
    g.friendship[CONS_SSANG] = 3;
    g.day_time = DAY_NIGHT + 120;
    tppx(&g, 11 * 16 + 8, 5 * 16 + 12);
    idle(&g, 4);
    game_talk_to(&g, CONS_SSANG);
    if (g.dlg.active) g.dlg.shown = g.dlg.text_len;
    idle(&g, 2);
    g.chapter_banner_frames = 0; g.toast_frames = 0;
    shot(&g, "shrine_awakening");

    /* 14 grand golden starlight fireworks True Ending */
    g.area = 1;
    g.chapter = 8;
    g.flags |= F_SHRINE_DONE;
    g.bot_mode = BOT_TRUE_ENDING;
    g.true_end_frames = 80;
    g.frames = 300;
    g.dlg.active = 0;
    shot(&g, "true_ending");
}

/* ======================================================================== */
/*  main                                                                   */
/* ======================================================================== */

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "checks";

    if (strcmp(mode, "shots") == 0) {
        if (argc > 2) g_outdir = argv[2];
        make_shots();
        printf("shots done\n");
        return 0;
    }
    if (strcmp(mode, "fuzz") == 0) {
        int n = argc > 2 ? atoi(argv[2]) : 20000;
        int bad = fuzz_run(n);
        return bad ? 1 : 0;
    }
    if (strcmp(mode, "checks") == 0) {
        printf("== PICKLE FOREST DS host checks ==\n");
        test_clock60();
        test_font();
        test_text_wrap_and_audit();
        test_title_and_arrival();
        test_pet_link();
        test_movement();
        test_full_story();
        test_quiz_fail_retry();
        test_festival_auto();
        test_house_bag_dex();
        test_save();
        test_v1_migration();
        test_island_npc_tiles();
        test_render_smoke();
        printf("checks: %d run, %d failed\n", check_count, fail_count);
        if (fail_count) return 1;
        printf("ALL CHECKS PASSED\n");
        return 0;
    }
    printf("usage: preview [checks|fuzz [n]|shots [dir]]\n");
    return 2;
}
