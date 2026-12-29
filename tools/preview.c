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
    CHECK(g.chapter == CHAPTER_FREE && (g.flags & F_ENDING_SEEN) && g.bot_mode == BOT_HUD, "credits -> endless free play");
    CHECK(has_sub(g.chapter_banner, "자유 놀이"), "free play banner");
    /* free play still lets you fish & walk around */
    tp(&g, 7, 11);
    press_a(&g);
    CHECK(g.bot_mode == BOT_FISH, "free play fishing still works");
    tap_rect(&g, FISH_CANCEL_X, FISH_CANCEL_Y, FISH_CANCEL_W, FISH_CANCEL_H);
    CHECK(g.bot_mode == BOT_HUD, "back to HUD");
    talk_to(&g, CONS_TIEUT);
    CHECK(g.dlg.active && has_sub(g.dlg.text, "조합한다"), "free play 트래버 quote");
    dlg_go(&g);

    /* save snapshot after the ending is exportable + importable */
    {
        uint8_t buf[SAVE_FILE_SIZE];
        Game h;
        int n = game_export_save(&g, buf, (int)sizeof(buf));
        CHECK(n == SAVE_FILE_SIZE, "ending save exports");
        game_init(&h);
        game_set_save_available(&h, 1);
        CHECK(game_import_save(&h, buf, n) == 1 && h.chapter == CHAPTER_FREE &&
              (h.flags & F_ENDING_SEEN) && h.met_mask == g.met_mask, "ending save imports");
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
    /* auto finish after the credits cap */
    idle(&g, CREDITS_LEN + 260);
    CHECK(g.chapter == CHAPTER_FREE && (g.flags & F_ENDING_SEEN), "credits auto-finish into free play");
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
    CHECK(n == SAVE_FILE_SIZE && SAVE_FILE_SIZE == 120, "save is 120 bytes");
    CHECK(buf[0] == 'P' && buf[1] == 'K' && buf[2] == 'F' && buf[3] == 'R', "magic PKFR");
    CHECK(buf[4] == 1 && buf[5] == 0 && buf[6] == 120 && buf[7] == 0, "version 1, size 120");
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
            { 2, 4, 2, "version 2 rejected" },
            { 3, 6, 119, "size field 119 rejected" },
            { 3, SAVE_OFF_CHAPTER, 0, "chapter 0 rejected" },
            { 3, SAVE_OFF_CHAPTER, 7, "chapter 7 rejected" },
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
            buf[SAVE_OFF_FLAGS] = (uint8_t)(fl & 0xFF); buf[SAVE_OFF_FLAGS + 1] = (uint8_t)(fl >> 8);
            uint32_t crc = game_crc32(buf + 12, SAVE_FILE_SIZE - 12);
            buf[8] = (uint8_t)crc; buf[9] = (uint8_t)(crc >> 8); buf[10] = (uint8_t)(crc >> 16); buf[11] = (uint8_t)(crc >> 24);
            game_init(&h); h.coins = 77;
            CHECK(game_import_save(&h, buf, SAVE_FILE_SIZE) == 0, "has_part + part_given together rejected");
        }
        /* gold glow without unlock */
        memcpy(buf, orig, SAVE_FILE_SIZE);
        {
            uint16_t fl = (uint16_t)((get16_test(buf + SAVE_OFF_FLAGS) | F_GOLD_GLOW) & ~F_GOLD_UNLOCKED);
            buf[SAVE_OFF_FLAGS] = (uint8_t)(fl & 0xFF); buf[SAVE_OFF_FLAGS + 1] = (uint8_t)(fl >> 8);
            uint32_t crc = game_crc32(buf + 12, SAVE_FILE_SIZE - 12);
            buf[8] = (uint8_t)crc; buf[9] = (uint8_t)(crc >> 8); buf[10] = (uint8_t)(crc >> 16); buf[11] = (uint8_t)(crc >> 24);
            game_init(&h); h.coins = 77;
            CHECK(game_import_save(&h, buf, SAVE_FILE_SIZE) == 0, "gold glow without unlock rejected");
        }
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
          game_import_save(&h, orig, 121) == 0, "wrong save lengths rejected");
    CHECK(game_import_save(&h, NULL, SAVE_FILE_SIZE) == 0 && game_import_save(NULL, orig, SAVE_FILE_SIZE) == 0,
          "NULL save arguments rejected");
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
}

static uint16_t get16_test(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }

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
    if (g->chapter < 1 || g->chapter > CHAPTER_FREE) return 0;
    if (g->day_time < 0 || g->day_time >= DAY_CYCLE) return 0;
    if (g->part_n < 0 || g->part_n > PART_MAX) return 0;
    if (g->bot_mode < 0 || g->bot_mode >= BOT_COUNT) return 0;
    if (g->dlg.nchoice < 0 || g->dlg.nchoice > DLG_MAX_CHOICE) return 0;
    if (g->dlg.shown < 0 || g->dlg.shown > g->dlg.text_len + 2) return 0;
    if (g->gather_mask & ~0x3F) return 0;
    if (g->furn_owned & ~0x0F) return 0;
    if (g->furn_placed & ~g->furn_owned) return 0;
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
    /* phase 2: random inputs deep inside the playable world */
    arrival_to_play(&g, 0, 0, 0);
    g.rng = 0xACE1FACEu;
    for (i = 0; i < frames - frames / 4; i++) {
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

    /* 08 citizen dex */
    arrival_to_play(&g, 0, 0, 0);
    g.met_mask = 0x3FFF;
    for (i = 0; i < CONS_COUNT; i++) g.friendship[i] = (uint8_t)(1 + (i % 4));
    g.friendship[CONS_TIEUT] = 5; g.friendship[CONS_IEUNG] = 4;
    g.bot_mode = BOT_DEX;
    g.dex_sel = CONS_TIEUT - 1;   /* 트래버? index 11 → row 5 */
    g.dex_sel = 11;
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

    /* 10 ending credits (over the night festival) */
    g.chapter = 5;
    g.day_time = DAY_NIGHT + 300;
    g.flags |= F_LIGHT_LIT | F_GOLD_GLOW | F_GOLD_UNLOCKED;
    g.bot_mode = BOT_CREDITS;
    g.credits_timer = 150;
    g.frames = 200;
    for (i = 0; i < CONS_COUNT; i++) g.fest_mask |= (1 << i);
    tppx(&g, 200, 226);
    g.chapter_banner_frames = 0; g.toast_frames = 0;
    shot(&g, "credits");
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
        test_render_smoke();
        printf("checks: %d run, %d failed\n", check_count, fail_count);
        if (fail_count) return 1;
        printf("ALL CHECKS PASSED\n");
        return 0;
    }
    printf("usage: preview [checks|fuzz [n]|shots [dir]]\n");
    return 2;
}
