/*
 * game.c - PICKLE FOREST DS (모여봐요 피클의 숲 DS) v1.0.0
 * Pure C99 game core: world map, story, dialogue scripts, fishing, house
 * decorating, dex, save file and TREVOR PET read-only link.
 * No libnds dependency: the exact same code runs in the NDS ROM and in the
 * host preview / test tool.
 */
#include <string.h>
#include "game.h"

/* ====================================================================== */
/*  small text helpers                                                     */
/* ====================================================================== */

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static int utf8_seq_len(const char *s)
{
    const unsigned char c = (unsigned char)s[0];
    int len, i;
    if (c < 0x80u) return 1;
    if ((c & 0xE0u) == 0xC0u) len = 2;
    else if ((c & 0xF0u) == 0xE0u) len = 3;
    else if ((c & 0xF8u) == 0xF0u) len = 4;
    else return 1;
    for (i = 1; i < len; i++)
        if ((s[i] & 0xC0u) != 0x80u) return 1;
    return len;
}

static int cp_decode(const char **pp)
{
    const unsigned char *p = (const unsigned char *)*pp;
    int cp, len;
    if (p[0] < 0x80u) { *pp += 1; return (int)p[0]; }
    if ((p[0] & 0xE0u) == 0xC0u && (p[1] & 0xC0u) == 0x80u) {
        cp = ((p[0] & 0x1Fu) << 6) | (p[1] & 0x3Fu); len = 2;
    } else if ((p[0] & 0xF0u) == 0xE0u && (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u) {
        cp = ((p[0] & 0x0Fu) << 12) | ((p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu); len = 3;
    } else if ((p[0] & 0xF8u) == 0xF0u && (p[1] & 0xC0u) == 0x80u &&
               (p[2] & 0xC0u) == 0x80u && (p[3] & 0xC0u) == 0x80u) {
        cp = ((p[0] & 0x07u) << 18) | ((p[1] & 0x3Fu) << 12) |
             ((p[2] & 0x3Fu) << 6) | (p[3] & 0x3Fu); len = 4;
    } else { *pp += 1; return '?'; }
    *pp += len;
    return cp;
}

static int cp_width(int cp)
{
    if (cp >= 0x20 && cp <= 0x7E) return 6;
    return 11;   /* Hangul, jamo, middot, hearts */
}

/* copy whole UTF-8 sequences only, always NUL terminated */
static void s_copy(char *dst, int cap, const char *src)
{
    int n = 0;
    if (!dst || cap <= 0) return;
    if (!src) { dst[0] = 0; return; }
    while (*src && n < cap - 1) {
        int len = utf8_seq_len(src);
        if (n + len > cap - 1) break;
        while (len--) dst[n++] = *src++;
    }
    dst[n] = 0;
}

static void s_cat(char *dst, int cap, const char *src)
{
    int n = str_len(dst);
    if (n >= cap - 1) return;
    while (*src && n < cap - 1) {
        int len = utf8_seq_len(src);
        if (n + len > cap - 1) break;
        while (len--) dst[n++] = *src++;
    }
    dst[n] = 0;
}

static void s_cat_int(char *dst, int cap, int v)
{
    char tmp[12];
    int n = 0;
    unsigned int u;
    if (v < 0) { s_cat(dst, cap, "-"); u = (unsigned int)(-v); }
    else u = (unsigned int)v;
    if (u == 0) tmp[n++] = '0';
    while (u > 0 && n < 11) { tmp[n++] = (char)('0' + (u % 10)); u /= 10; }
    while (n > 0) {
        char one[2];
        one[0] = tmp[--n];
        one[1] = 0;
        s_cat(dst, cap, one);
    }
}

/* number of code points in a UTF-8 string */
static int utf8_cps(const char *s)
{
    int n = 0;
    while (*s) { int len = utf8_seq_len(s); s += len > 0 ? len : 1; n++; }
    return n;
}

/* word-wrap text to maxw pixels.  Stores at most max_lines into lines
 * (each 72 bytes), and returns the TOTAL number of lines the text needs. */
int game_text_wrap(const char *s, int maxw, char lines[][72], int max_lines)
{
    int total = 0;
    if (!s) return 0;
    for (;;) {
        char cur[72];
        int cl = 0, w = 0;
        cur[0] = 0;
        while (*s == ' ') s++;
        if (!*s) break;
        for (;;) {
            const char *q = s;
            int ww = 0, wl = 0;
            while (*q && *q != ' ') {
                int len = utf8_seq_len(q);
                int cp = cp_decode(&q);
                ww += cp_width(cp);
                wl += len;
            }
            if (wl == 0) break;
            if (cl == 0) {
                if (ww <= maxw) {
                    int k;
                    for (k = 0; k < wl; k++) cur[cl++] = s[k];
                    cur[cl] = 0;
                    w = ww;
                    s = q;
                    while (*s == ' ') s++;
                    if (!*s) break;
                    continue;
                }
                /* a single word wider than the line: hard-break it */
                {
                    const char *r = s;
                    while (*r) {
                        const char *r0 = r;
                        int cp = cp_decode(&r);
                        int cw = cp_width(cp);
                        int len = (int)(r - r0);
                        if (cl > 0 && w + cw > maxw) { r = r0; break; }
                        if (cl + len >= 71) { r = r0; break; }
                        while (len--) cur[cl++] = *r0++;
                        w += cw;
                    }
                    cur[cl] = 0;
                    if (r == q) {
                        s = r;
                        while (*s == ' ') s++;
                    } else {
                        s = r;
                    }
                    break;
                }
            } else {
                if (w + 6 + ww <= maxw && cl + 1 + wl < 72) {
                    int k;
                    cur[cl++] = ' ';
                    for (k = 0; k < wl; k++) cur[cl++] = s[k];
                    cur[cl] = 0;
                    w += 6 + ww;
                    s = q;
                    while (*s == ' ') s++;
                    if (!*s) break;
                    continue;
                }
                break;
            }
        }
        if (cl > 0) {
            if (total < max_lines && lines) s_copy(lines[total], 72, cur);
            total++;
        }
    }
    return total;
}

/* ====================================================================== */
/*  content tables                                                         */
/* ====================================================================== */

const char *const cons_glyph[CONS_COUNT] = {
    "ㄱ", "ㄴ", "ㄷ", "ㄹ", "ㅁ", "ㅂ", "ㅅ",
    "ㅇ", "ㅈ", "ㅊ", "ㅋ", "ㅌ", "ㅍ", "ㅎ"
};

const uint8_t cons_rgb[CONS_COUNT][3] = {
    { 0xEA, 0x44, 0x36 },   /* ㄱ red          */
    { 0xF0, 0x80, 0x24 },   /* ㄴ orange       */
    { 0xF4, 0xE0, 0x30 },   /* ㄷ yellow       */
    { 0x7A, 0xD6, 0x20 },   /* ㄹ lime         */
    { 0x30, 0xB8, 0xF4 },   /* ㅁ sky blue     */
    { 0x28, 0x78, 0xEE },   /* ㅂ blue         */
    { 0xA0, 0x28, 0xF0 },   /* ㅅ purple       */
    { 0xD8, 0xA0, 0xF0 },   /* ㅇ lavender     */
    { 0xE8, 0x30, 0x78 },   /* ㅈ hot pink     */
    { 0xF4, 0xB0, 0xC8 },   /* ㅊ pastel pink  */
    { 0xE8, 0xDE, 0xC0 },   /* ㅋ cream        */
    { 0x68, 0xF0, 0xD8 },   /* ㅌ mint (트래버) */
    { 0x28, 0xC8, 0x48 },   /* ㅍ green        */
    { 0x98, 0xB8, 0xF4 }    /* ㅎ periwinkle   */
};

const char *const cons_name[CONS_COUNT] = {
    "기역이", "니은이", "도토리", "라임", "미음이", "비읍이", "소나",
    "오목이", "지읒이", "치읓이", "키보드", "트래버", "피읖이", "히읗이"
};

const char *const cons_role[CONS_COUNT] = {
    "우체부", "상점 주인", "숲지기", "정원사", "요리사", "목수", "낚시꾼",
    "수수께끼 선생님", "화가", "음악가", "서버실 기술자", "숲의 길잡이",
    "뱃사공", "웃음 대장"
};

const char *const cons_fav[CONS_COUNT] = {
    "편지 왔어요! 오늘도 반가워요!",
    "어서 오세요! 상점은 처음이죠?",
    "도토리랑 나뭇가지, 최고예요!",
    "꽃이 피면 세상이 환해져요!",
    "냠냠! 오늘 국은 딸기국이에요!",
    "뚝딱뚝딱! 뭐든 고쳐 드려요!",
    "연못에 물고기가 춤을 춰요!",
    "오목조목! 수수께끼 좋아하세요?",
    "반짝반짝! 별빛을 색으로 그려요!",
    "치읓치읓! 축제 노래 연습 중!",
    "서버실 팬 소리가 자장가 같아요!",
    "우리는 다 만들지 않는다. 조합한다!",
    "파도처럼 출렁! 연못 나룻배 어때요?",
    "하하하! 웃으면 별빛도 반짝여요!"
};

const char *const cons_greet[CONS_COUNT] = {
    "편지 배달 준비 완료예요!",
    "축제 간식 준비하고 있어요!",
    "도토리로 장식할 거예요!",
    "꽃 화환을 만들고 있어요!",
    "축제 별식 만드는 중이에요!",
    "무대를 뚝딱 만들고 있어요!",
    "물고기 잔치도 열어요!",
    "수수께끼 대회도 열 거예요!",
    "별빛 현수막을 그렸어요!",
    "축제 노래를 불러 줄게요!",
    "등대 불이 잘 들어왔어요!",
    "축제를 기다려요!",
    "나룻배에 등불을 달았어요!",
    "웃음 대포 준비 완료예요!"
};

uint16_t cons_color(int c)
{
    if (c < 0 || c >= CONS_COUNT) return RGB8(255, 255, 255);
    return RGB8(cons_rgb[c][0], cons_rgb[c][1], cons_rgb[c][2]);
}

const char *const player_color_name[PC_COUNT] = { "민트", "하늘", "분홍", "황금 420" };
const uint8_t player_color_rgb[PC_COUNT][3] = {
    { 0x68, 0xF0, 0xD8 },   /* 민트 */
    { 0x30, 0xB8, 0xF4 },   /* 하늘 */
    { 0xF4, 0x78, 0xA8 },   /* 분홍 */
    { 0xF4, 0xC8, 0x30 }    /* 황금 420 */
};

const char *const furn_name[FURN_COUNT] = { "책상", "침대", "어항(-2어)", "미니 서버" };
const int furn_cost[FURN_COUNT] = { 20, 40, 60, 80 };
const char *const furn_desc[FURN_COUNT] = {
    "나무 책상", "폭신폭신 침대", "-2어가 헤엄쳐요", "깜빡깜빡 서버"
};

const char *const fish_name[3] = { "피클 붕어", "-2어", "황금 420 붕어" };
const int fish_reward[3] = { 8, 20, 42 };

const char *const quiz_q[3] = {
    "오목조목! 첫 번째 문제! 별빛 조각은 모두 몇 개일까요?",
    "두 번째 문제! 420 등대가 빛나면 가장 먼저 찾아오는 건?",
    "마지막 문제! 우리는 다 만들지 않는다. 우리는 무엇을 할까요?"
};
const char *const quiz_opt[3][3] = {
    { "2개", "3개", "5개" },
    { "별빛", "비", "눈" },
    { "조합한다", "잊는다", "운다" }
};
const int quiz_ans[3] = { 1, 0, 0 };

const char *const chapter_titles[7] = {
    "",
    "제1장 · 도착",
    "제2장 · 세 개의 조각",
    "제3장 · 420 등대 복구",
    "제4장 · 별빛 축제 준비",
    "제5장 · 조합의 별빛 축제",
    "자유 놀이"
};

/* ====================================================================== */
/*  world map                                                              */
/* ====================================================================== */

static const char *const kMap[WORLD_H] = {
    "TTTTTTTTTTTTTTTTTTTTTTTT",
    "T......................T",
    "T......................T",
    "T.........,##.,.....,..T",
    "T..........##..........T",
    "T.....:....##..........T",
    "T.....:..######..###...T",
    "T.....:..######.,###...T",
    "T..#################...T",
    "T........######........T",
    "T.,,...,.######....,,.,T",
    "T....:::::..:::FFF.....T",
    "T,~~~=~~~,.,:.:::::....T",
    "T.~~~=~~~,..:.........,T",
    "T.~~~=~~~,..:..........T",
    "T.~~~=~~~,..:..........T",
    "T....::::::::::::::....T",
    "TTTTTTTTTTTTTTTTTTTTTTTT"
};

const StructureDef str_defs[STR_COUNT_TOTAL] = {
    { STR_HOUSE,      3,  6, 2, 2, -1 },
    { STR_SHOP,       5,  3, 2, 2, CONS_NIEUN },
    { STR_SERVER,     17, 4, 3, 2, CONS_KIEUK },
    { STR_JOHAB,      11, 8, 2, 2, -1 },
    { STR_LIGHTHOUSE, 11, 1, 2, 2, -1 },
    { STR_COTTAGE,    1,  3, 2, 2, CONS_MIEUM },
    { STR_COTTAGE,    8,  2, 2, 2, CONS_GIYEOK },
    { STR_COTTAGE,    15, 2, 2, 2, CONS_CHIEUT },
    { STR_COTTAGE,    21, 6, 2, 2, CONS_JIEUT },
    { STR_COTTAGE,    19, 12, 2, 2, CONS_PIEUP },
    { STR_COTTAGE,    1,  8, 2, 2, CONS_BIEUP }
};

const uint8_t bed_tiles[BED_COUNT][2] = { { 15, 11 }, { 16, 11 }, { 17, 11 } };

const uint8_t spot_tiles[GATHER_COUNT][3] = {
    { 0, 3, 2 },    /* wood  */
    { 0, 21, 3 },   /* wood  */
    { 0, 18, 15 },  /* wood  */
    { 1, 2, 10 },   /* berry */
    { 1, 20, 10 },  /* berry */
    { 1, 10, 4 }    /* berry */
};

static const uint8_t kNpcTile[CONS_COUNT][2] = {
    { 13, 8 },   /* ㄱ 기역이  */
    { 6, 5 },    /* ㄴ 니은이  */
    { 19, 10 },  /* ㄷ 도토리  */
    { 18, 12 },  /* ㄹ 라임    */
    { 13, 12 },  /* ㅁ 미음이  */
    { 3, 10 },   /* ㅂ 비읍이  */
    { 9, 13 },   /* ㅅ 소나    */
    { 9, 7 },    /* ㅇ 오목이  */
    { 16, 7 },   /* ㅈ 지읒이  */
    { 13, 5 },   /* ㅊ 치읓이  */
    { 18, 7 },   /* ㅋ 키보드  */
    { 10, 10 },  /* ㅌ 트래버  */
    { 9, 14 },   /* ㅍ 피읖이  */
    { 11, 12 }   /* ㅎ 히읗이  */
};

/* festival ring around 조합의 나무 (cos/sin * 4096, angle = i*2pi/14 - pi/2 + pi/14) */
static const int16_t kCos14[14] = { 911, 2554, 3690, 4096, 3690, 2554, 911, -911, -2554, -3690, -4096, -3690, -2554, -911 };
static const int16_t kSin14[14] = { -3993, -3202, -1777, 0, 1777, 3202, 3993, 3993, 3202, 1777, 0, -1777, -3202, -3993 };

int map_char(int tx, int ty)
{
    if (tx < 0 || ty < 0 || tx >= WORLD_W || ty >= WORLD_H) return 'T';
    return kMap[ty][tx];
}

int map_tile_kind(int tx, int ty)
{
    char c = (char)map_char(tx, ty);
    switch (c) {
        case ',': return T_MEADOW;
        case '#': return T_STONE;
        case ':': return T_DIRT;
        case '~': return T_WATER;
        case '=': return T_BRIDGE;
        case 'F': return T_SOIL;
        case 'T': return T_GRASS;
        default:  return T_GRASS;
    }
}

int map_bed_index(int tx, int ty)
{
    int i;
    for (i = 0; i < BED_COUNT; i++)
        if (bed_tiles[i][0] == tx && bed_tiles[i][1] == ty) return i;
    return -1;
}

int map_walkable(const Game *g, int tx, int ty)
{
    char c;
    int i;
    (void)g;
    if (tx < 0 || ty < 0 || tx >= WORLD_W || ty >= WORLD_H) return 0;
    c = kMap[ty][tx];
    if (c == 'T' || c == '~' || c == 'F') return 0;
    for (i = 0; i < STR_COUNT_TOTAL; i++) {
        const StructureDef *d = &str_defs[i];
        if (tx >= (int)d->tx && tx < (int)d->tx + (int)d->tw &&
            ty >= (int)d->ty && ty < (int)d->ty + (int)d->th) return 0;
    }
    return 1;
}

void structure_anchor(int idx, int *ax, int *ay)
{
    const StructureDef *d;
    if (idx < 0 || idx >= STR_COUNT_TOTAL) {
        if (ax) *ax = 0;
        if (ay) *ay = 0;
        return;
    }
    d = &str_defs[idx];
    if (ax) *ax = ((int)d->tx * 2 + (int)d->tw) * 8;
    if (ay) *ay = ((int)d->ty + (int)d->th) * 16 + 6;
}

int bed_center(int i, int *wx, int *wy)
{
    if (i < 0 || i >= BED_COUNT) return 0;
    if (wx) *wx = (int)bed_tiles[i][0] * 16 + 8;
    if (wy) *wy = (int)bed_tiles[i][1] * 16 + 14;
    return 1;
}

int spot_center(int i, int *wx, int *wy)
{
    if (i < 0 || i >= GATHER_COUNT) return 0;
    if (wx) *wx = (int)spot_tiles[i][1] * 16 + 8;
    if (wy) *wy = (int)spot_tiles[i][2] * 16 + 12;
    return 1;
}

void npc_pos(const Game *g, int cons, int *wx, int *wy, int *hop)
{
    int x, y, hp = 0;
    if (cons < 0 || cons >= CONS_COUNT) {
        if (wx) *wx = 0;
        if (wy) *wy = 0;
        if (hop) *hop = 0;
        return;
    }
    if (g && (g->chapter == 5)) {
        /* festival & credits: everyone gathers around 조합의 나무 */
        x = 192 + (kCos14[cons] * 72) / 4096;
        y = 156 + (kSin14[cons] * 40) / 4096;
        hp = ((g->frames / 10 + cons * 3) & 1);
    } else {
        x = (int)kNpcTile[cons][0] * 16 + 8;
        y = (int)kNpcTile[cons][1] * 16 + 12;
        hp = ((g->frames / 14 + cons * 3) & 1);
    }
    if (wx) *wx = x;
    if (wy) *wy = y;
    if (hop) *hop = hp;
}

/* ====================================================================== */
/*  TREVOR PET DS read-only link (trevor_pet.sav, TRVP v3 336 B)          */
/* ====================================================================== */

static const char *const pet_name_syms[57] = {
    "", "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M",
    "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z",
    "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", " ",
    "앱", "트", "래", "버", "민", "게", "임", "그", "킬", "러",
    "권", "팝", "은", "우", "대", "표", "님", "주", "인"
};

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF); p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void pet_name_unpack(uint32_t packed, char *dst, int cap)
{
    int k, n = 0;
    if (cap <= 0) return;
    dst[0] = 0;
    for (k = 0; k < 5; k++) {
        int sym = (int)((packed >> (k * 6)) & 63u);
        const char *ss;
        if (sym <= 0 || sym >= 57) break;
        ss = pet_name_syms[sym];
        while (*ss) {
            if (n + 1 >= cap) { dst[n] = 0; return; }
            dst[n++] = *ss++;
        }
    }
    dst[n] = 0;
}

int pet_link_parse(const uint8_t *buf, int len, PetLink *out)
{
    uint16_t ver, size;
    uint32_t crc, level;
    int stage, form;

    if (!out) return 0;
    out->linked = 0; out->stage = 0; out->level = 0; out->secret_form = 0;
    out->owner_set = 0; out->owner[0] = 0;
    if (!buf) return 0;
    if (len != PET_SAVE_SIZE) return 0;
    if (buf[0] != 'T' || buf[1] != 'R' || buf[2] != 'V' || buf[3] != 'P') return 0;
    ver = get16(buf + 4);
    size = get16(buf + 6);
    if (ver != PET_SAVE_VERSION || size != PET_SAVE_SIZE) return 0;
    crc = get32(buf + PET_SAVE_OFF_CRC);
    if (crc != game_crc32(buf + PET_SAVE_CRC_BASE, PET_SAVE_SIZE - PET_SAVE_CRC_BASE)) return 0;

    stage = (int)buf[PET_SAVE_OFF_STAGE];
    level = get32(buf + PET_SAVE_OFF_LEVEL);
    form = (int)buf[PET_SAVE_OFF_FORM];
    if (stage < PET_STAGE_EGG || stage > PET_STAGE_PRO) return 0;
    if (level > 99u) return 0;
    if (form < 0 || form >= PET_FORM_COUNT) return 0;
    if (stage < PET_STAGE_PRO) form = PET_FORM_NONE;

    out->linked = 1;
    out->stage = stage;
    out->level = (level < 1u) ? 1 : (int)level;
    out->secret_form = form;
    if (buf[PET_SAVE_OFF_OWNER_SET] == 1) {
        pet_name_unpack(get32(buf + PET_SAVE_OFF_OWNER), out->owner, (int)sizeof(out->owner));
        if (out->owner[0]) out->owner_set = 1;
    }
    return 1;
}

void game_link_pet_info(Game *g, const PetLink *info)
{
    if (!g) return;
    g->pet.linked = 0; g->pet.stage = 0; g->pet.level = 0; g->pet.secret_form = 0;
    g->pet.owner_set = 0; g->pet.owner[0] = 0;
    if (!info || !info->linked) return;
    if (info->stage < PET_STAGE_EGG || info->stage > PET_STAGE_PRO) return;
    if (info->secret_form < PET_FORM_NONE || info->secret_form >= PET_FORM_COUNT) return;
    g->pet = *info;
    g->pet.linked = 1;
    if (g->pet.level < 1) g->pet.level = 1;
    if (g->pet.level > 99) g->pet.level = 99;
    if (g->pet.stage < PET_STAGE_PRO) g->pet.secret_form = PET_FORM_NONE;
    g->pet.owner[sizeof(g->pet.owner) - 1] = 0;
    g->pet.owner_set = g->pet.owner[0] ? 1 : 0;
}

const char *pet_stage_name(int stage)
{
    switch (stage) {
        case PET_STAGE_EGG: return "알";
        case PET_STAGE_BABY: return "아기";
        case PET_STAGE_KID: return "꼬마";
        case PET_STAGE_PRO: return "프로";
        default: return "";
    }
}

const char *pet_form_name(int form)
{
    switch (form) {
        case PET_FORM_KING: return "황금 왕";
        case PET_FORM_CYBER: return "사이버 420";
        case PET_FORM_SPACE: return "우주 트래버";
        default: return "";
    }
}

/* "권은우님 · 우주 트래버" or "" when no pet save is linked */
void game_pet_badge_line(const Game *g, char *buf)
{
    const char *form;
    int n;
    if (!buf) return;
    buf[0] = 0;
    if (!g || !g->pet.linked) return;
    form = (g->pet.secret_form != PET_FORM_NONE) ? pet_form_name(g->pet.secret_form)
                                                 : pet_stage_name(g->pet.stage);
    if (g->pet.owner_set && g->pet.owner[0]) {
        s_copy(buf, 64, g->pet.owner);
        n = str_len(buf);
        if (n >= 3 && (unsigned char)buf[n - 3] == 0xEB &&
            (unsigned char)buf[n - 2] == 0x8B && (unsigned char)buf[n - 1] == 0x98) {
            s_cat(buf, 64, " · ");
            s_cat(buf, 64, form);
        } else {
            s_cat(buf, 64, "님 · ");
            s_cat(buf, 64, form);
        }
    } else {
        s_copy(buf, 64, form);
    }
}

/* ====================================================================== */
/*  CRC32 + save file ("PKFR" v1, 120 bytes)                               */
/* ====================================================================== */

uint32_t game_crc32(const uint8_t *data, int len)
{
    uint32_t crc = 0xFFFFFFFFu;
    int i, k;
    if (!data) return 0;
    for (i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (k = 0; k < 8; k++)
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
    }
    return crc ^ 0xFFFFFFFFu;
}

/* valid UTF-8, drawable by gfx_text, 1..12 code points */
static int name_valid(const char *s)
{
    int n = 0;
    if (!s || !s[0]) return 0;
    while (*s) {
        const char *p = s;
        int cp = cp_decode(&p);
        int len = (int)(p - s);
        if (len <= 0 || !gfx_glyph_exists((uint32_t)cp)) return 0;
        if (cp < 0x20) return 0;
        s = p;
        n++;
        if (n > 12) return 0;
    }
    return n >= 1;
}

int game_export_save(const Game *g, uint8_t *buf, int cap)
{
    int i;
    if (!g || !buf || cap < SAVE_FILE_SIZE) return 0;
    memset(buf, 0, SAVE_FILE_SIZE);
    buf[0] = 'P'; buf[1] = 'K'; buf[2] = 'F'; buf[3] = 'R';
    put16(buf + 4, (uint16_t)SAVE_VERSION);
    put16(buf + 6, (uint16_t)SAVE_FILE_SIZE);
    put16(buf + SAVE_OFF_PX, (uint16_t)clampi(g->px, 0, WORLD_PX_W - 1));
    put16(buf + SAVE_OFF_PY, (uint16_t)clampi(g->py, 0, WORLD_PX_H - 1));
    put32(buf + SAVE_OFF_COINS, g->coins);
    put32(buf + SAVE_OFF_RNG, g->rng);
    put16(buf + SAVE_OFF_DAYTIME, (uint16_t)g->day_time);
    buf[SAVE_OFF_CHAPTER] = (uint8_t)g->chapter;
    buf[SAVE_OFF_SEEDS] = (uint8_t)clampi(g->seeds, 0, CAP_ITEMS);
    buf[SAVE_OFF_WOOD] = (uint8_t)clampi(g->wood, 0, CAP_ITEMS);
    buf[SAVE_OFF_BERRY] = (uint8_t)clampi(g->berry, 0, CAP_ITEMS);
    buf[SAVE_OFF_FISH] = (uint8_t)clampi(g->fish, 0, CAP_ITEMS);
    buf[SAVE_OFF_FISH_M2] = (uint8_t)clampi(g->fish_m2, 0, CAP_ITEMS);
    buf[SAVE_OFF_FISH_GOLD] = (uint8_t)clampi(g->fish_gold, 0, CAP_ITEMS);
    buf[SAVE_OFF_SHARDS] = (uint8_t)clampi(g->shards, 0, CAP_SHARDS);
    buf[SAVE_OFF_Q_FLOWER] = (uint8_t)clampi(g->quest_flower, 0, BED_COUNT);
    buf[SAVE_OFF_Q_FISH] = (uint8_t)clampi(g->quest_fish, 0, 2);
    buf[SAVE_OFF_Q_GATHER] = (uint8_t)clampi(g->quest_gather, 0, 3);
    buf[SAVE_OFF_CHEER] = (uint8_t)clampi(g->cheer, 0, CHEER_MAX);
    put16(buf + SAVE_OFF_FLAGS, (uint16_t)(g->flags & F_ALL_BITS));
    put16(buf + SAVE_OFF_GREET, (uint16_t)(g->greet_mask & 0x3FFF));
    put16(buf + SAVE_OFF_MET, (uint16_t)(g->met_mask & 0x3FFF));
    for (i = 0; i < CONS_COUNT; i++) buf[SAVE_OFF_FRIEND + i] = (uint8_t)clampi(g->friendship[i], 0, 5);
    for (i = 0; i < BED_COUNT; i++) buf[SAVE_OFF_FLOWERS + i] = (uint8_t)clampi(g->flower_state[i], 0, 2);
    buf[SAVE_OFF_GATHER] = (uint8_t)(g->gather_mask & 0x3F);
    buf[SAVE_OFF_FURN_OWNED] = (uint8_t)(g->furn_owned & 0x0F);
    buf[SAVE_OFF_FURN_PLACED] = (uint8_t)(g->furn_placed & 0x0F);
    buf[SAVE_OFF_QUIZ_IDX] = (uint8_t)clampi(g->quiz_idx, 0, 3);
    buf[SAVE_OFF_PCOLOR] = (uint8_t)clampi(g->player_color, 0, PC_COUNT - 1);
    {
        int n = str_len(g->player_name);
        if (n > SAVE_NAME_CAP - 1) n = SAVE_NAME_CAP - 1;
        memcpy(buf + SAVE_OFF_PNAME, g->player_name, (size_t)n);
        n = str_len(g->town_name);
        if (n > SAVE_NAME_CAP - 1) n = SAVE_NAME_CAP - 1;
        memcpy(buf + SAVE_OFF_TNAME, g->town_name, (size_t)n);
    }
    put32(buf + 8, game_crc32(buf + 12, SAVE_FILE_SIZE - 12));
    return SAVE_FILE_SIZE;
}

static int name_field_valid(const uint8_t *p, int cap, char *out)
{
    int n = 0;
    char tmp[SAVE_NAME_CAP];
    while (n < cap && p[n] != 0) {
        if (n >= cap) return 0;
        tmp[n] = (char)p[n];
        n++;
        if (n >= cap) return 0;
    }
    if (n >= cap) return 0;               /* no NUL terminator */
    tmp[n] = 0;
    /* trailing bytes must be zero */
    {
        int k;
        for (k = n + 1; k < cap; k++) if (p[k] != 0) return 0;
    }
    if (!name_valid(tmp)) return 0;
    if (out) s_copy(out, cap, tmp);
    return 1;
}

int game_import_save(Game *g, const uint8_t *buf, int len)
{
    int i;
    uint32_t crc, stored;
    uint16_t flags;
    int px, py;
    char pname[SAVE_NAME_CAP], tname[SAVE_NAME_CAP];

    if (!g || !buf) return 0;
    if (len != SAVE_FILE_SIZE) return 0;
    if (buf[0] != 'P' || buf[1] != 'K' || buf[2] != 'F' || buf[3] != 'R') return 0;
    if (get16(buf + 4) != SAVE_VERSION) return 0;
    if (get16(buf + 6) != SAVE_FILE_SIZE) return 0;
    crc = game_crc32(buf + 12, SAVE_FILE_SIZE - 12);
    stored = get32(buf + 8);
    if (crc != stored) return 0;

    /* reserved bytes must be zero */
    for (i = SAVE_OFF_RESERVED; i < SAVE_FILE_SIZE; i++) if (buf[i] != 0) return 0;

    px = get16(buf + SAVE_OFF_PX);
    py = get16(buf + SAVE_OFF_PY);
    if (px < 0 || px >= WORLD_PX_W || py < 0 || py >= WORLD_PX_H) return 0;
    if (get32(buf + SAVE_OFF_COINS) > (uint32_t)COINS_MAX) return 0;
    if (get16(buf + SAVE_OFF_DAYTIME) >= DAY_CYCLE) return 0;
    if (buf[SAVE_OFF_CHAPTER] < 1 || buf[SAVE_OFF_CHAPTER] > CHAPTER_FREE) return 0;
    if (buf[SAVE_OFF_SEEDS] > CAP_ITEMS || buf[SAVE_OFF_WOOD] > CAP_ITEMS || buf[SAVE_OFF_BERRY] > CAP_ITEMS) return 0;
    if (buf[SAVE_OFF_FISH] > CAP_ITEMS || buf[SAVE_OFF_FISH_M2] > CAP_ITEMS || buf[SAVE_OFF_FISH_GOLD] > CAP_ITEMS) return 0;
    if (buf[SAVE_OFF_FISH_M2] > buf[SAVE_OFF_FISH] || buf[SAVE_OFF_FISH_GOLD] > buf[SAVE_OFF_FISH]) return 0;
    if (buf[SAVE_OFF_SHARDS] > CAP_SHARDS) return 0;
    if (buf[SAVE_OFF_Q_FLOWER] > BED_COUNT || buf[SAVE_OFF_Q_FISH] > 2 || buf[SAVE_OFF_Q_GATHER] > 3) return 0;
    if (buf[SAVE_OFF_CHEER] > CHEER_MAX) return 0;
    flags = get16(buf + SAVE_OFF_FLAGS);
    if (flags & (uint16_t)~F_ALL_BITS) return 0;
    if ((flags & F_HAS_PART) && (flags & F_PART_GIVEN)) return 0;
    if ((flags & F_GOLD_GLOW) && !(flags & F_GOLD_UNLOCKED)) return 0;
    if (get16(buf + SAVE_OFF_GREET) & (uint16_t)~0x3FFFu) return 0;
    if (get16(buf + SAVE_OFF_MET) & (uint16_t)~0x3FFFu) return 0;
    for (i = 0; i < CONS_COUNT; i++) if (buf[SAVE_OFF_FRIEND + i] > 5) return 0;
    for (i = 0; i < BED_COUNT; i++) if (buf[SAVE_OFF_FLOWERS + i] > 2) return 0;
    if (buf[SAVE_OFF_GATHER] & (uint8_t)~0x3Fu) return 0;
    if (buf[SAVE_OFF_FURN_OWNED] & (uint8_t)~0x0Fu) return 0;
    if (buf[SAVE_OFF_FURN_PLACED] & (uint8_t)~0x0Fu) return 0;
    if (buf[SAVE_OFF_FURN_PLACED] & (uint8_t)~buf[SAVE_OFF_FURN_OWNED]) return 0;
    if (buf[SAVE_OFF_QUIZ_IDX] > 3) return 0;
    if (buf[SAVE_OFF_PCOLOR] >= PC_COUNT) return 0;
    if (!name_field_valid(buf + SAVE_OFF_PNAME, SAVE_NAME_CAP, pname)) return 0;
    if (!name_field_valid(buf + SAVE_OFF_TNAME, SAVE_NAME_CAP, tname)) return 0;

    /* all checks passed: commit */
    g->px = px;
    g->py = py;
    g->coins = get32(buf + SAVE_OFF_COINS);
    g->rng = get32(buf + SAVE_OFF_RNG);
    if (g->rng == 0) g->rng = 0x4200C0DEu;
    g->day_time = get16(buf + SAVE_OFF_DAYTIME);
    g->chapter = buf[SAVE_OFF_CHAPTER];
    g->seeds = buf[SAVE_OFF_SEEDS];
    g->wood = buf[SAVE_OFF_WOOD];
    g->berry = buf[SAVE_OFF_BERRY];
    g->fish = buf[SAVE_OFF_FISH];
    g->fish_m2 = buf[SAVE_OFF_FISH_M2];
    g->fish_gold = buf[SAVE_OFF_FISH_GOLD];
    g->shards = buf[SAVE_OFF_SHARDS];
    g->quest_flower = buf[SAVE_OFF_Q_FLOWER];
    g->quest_fish = buf[SAVE_OFF_Q_FISH];
    g->quest_gather = buf[SAVE_OFF_Q_GATHER];
    g->cheer = buf[SAVE_OFF_CHEER];
    g->flags = (uint32_t)flags;
    g->greet_mask = get16(buf + SAVE_OFF_GREET);
    g->met_mask = get16(buf + SAVE_OFF_MET);
    for (i = 0; i < CONS_COUNT; i++) g->friendship[i] = buf[SAVE_OFF_FRIEND + i];
    for (i = 0; i < BED_COUNT; i++) { g->flower_state[i] = buf[SAVE_OFF_FLOWERS + i]; g->flower_timer[i] = 0; }
    g->gather_mask = buf[SAVE_OFF_GATHER];
    g->furn_owned = buf[SAVE_OFF_FURN_OWNED];
    g->furn_placed = buf[SAVE_OFF_FURN_PLACED];
    g->quiz_idx = buf[SAVE_OFF_QUIZ_IDX];
    g->player_color = buf[SAVE_OFF_PCOLOR];
    s_copy(g->player_name, sizeof(g->player_name), pname);
    s_copy(g->town_name, sizeof(g->town_name), tname);
    g->save_loaded = 1;
    g->cam_x_q8 = g->px << 8;
    g->pdir = 0;
    g->moving = 0;
    g->camera_snap = 1;
    return 1;
}

/* ====================================================================== */
/*  story scripts (multi-beat dialogues)                                   */
/* ====================================================================== */

#define SP_T(c, e, t) { (int8_t)(c), (int8_t)(e), 0, 0, 0, (t), { 0, 0, 0 } }
#define SP_C1(c, e, t, act, ag, ch1) { (int8_t)(c), (int8_t)(e), 1, (int8_t)(act), (int16_t)(ag), (t), { (ch1), 0, 0 } }
#define SP_C2(c, e, t, act, ag, ch1, ch2) { (int8_t)(c), (int8_t)(e), 2, (int8_t)(act), (int16_t)(ag), (t), { (ch1), (ch2), 0 } }
#define SP_C3(c, e, t, act, ag, ch1, ch2, ch3) { (int8_t)(c), (int8_t)(e), 3, (int8_t)(act), (int16_t)(ag), (t), { (ch1), (ch2), (ch3) } }
#define SCRIPT_LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ----- Chapter 1: 도착 (after the bus arrival intro page) ----- */
static const ScriptPage kScriptCh1[] = {
    SP_T(CONS_TIEUT, 0, "저기 큰 나무가 보이죠? 그게 조합의 나무예요. 원래 밤마다 별빛이 반짝반짝했는데, 요즘은 하나도 안 빛나요."),
    SP_T(CONS_TIEUT, 3, "이유를 알아요. 피클 14명이 저마다 자기 자리에서 바빠져서, 다 같이 모여 조합하는 걸 잊어버린 거예요."),
    SP_C2(CONS_TIEUT, 1, "그런데 오셨으니 희망이 생겼어요! 별빛 조각 3개를 모아 주실 수 있나요?", DLG_CH1_WELCOME, 0, "당연하죠!", "무섭지만 해볼게요!"),
    SP_T(CONS_TIEUT, 1, "고마워요! 도끼와 낚싯대, 그리고 꽃씨 3개를 드릴게요."),
    SP_T(CONS_TIEUT, 0, "화단의 라임, 연못의 소나, 숲의 도토리. 세 친구가 별빛 조각을 하나씩 간직하고 있어요. 도와주고 조각을 받아 오세요!")
};

/* ----- Chapter 2: 세 개의 조각 ----- */
static const ScriptPage kLimeIntro[] = {
    SP_T(CONS_RIEUL, 1, "안녕! 나는 정원사 라임이야. 화단에 꽃이 하나도 안 피어서 속상해."),
    SP_T(CONS_RIEUL, 0, "꽃은 별빛을 먹고 자라거든. 내가 가진 별빛 조각도 꽃씨처럼 작아졌어."),
    SP_C2(CONS_RIEUL, 1, "저기 화단 세 곳에 꽃씨를 심어 줄래? 꽃 세 송이가 피면 별빛 조각을 줄게!", DLG_LIME_TALK, 0, "좋아!", "조금 이따가!")
};
static const ScriptPage kLimeDone[] = {
    SP_T(CONS_RIEUL, 1, "와아! 꽃 세 송이가 활짝 폈어요! 꽃잎에 별빛이 반짝반짝!"),
    SP_T(CONS_RIEUL, 0, "꽃이 피려면 씨앗 하나, 물 한 모금, 그리고 별빛이 함께 조합돼야 해. 혼자서는 못 피는 꽃이야."),
    SP_T(CONS_RIEUL, 1, "이건 내 별빛 조각! 꼭 조합의 나무에 돌려줘!")
};

static const ScriptPage kSonaIntro[] = {
    SP_T(CONS_SIOT, 1, "안녕! 나는 연못지기 소나야. 연못에 물고기 그림자가 살아났어!"),
    SP_T(CONS_SIOT, 0, "연못 깊은 곳엔 -2어라는 신비한 물고기도 산다는 전설이 있지. 아무도 못 잡았다고!"),
    SP_C2(CONS_SIOT, 1, "물고기를 두 마리만 잡아 줄래? 그럼 별빛 조각을 줄게!", DLG_SONA_TALK, 0, "좋아!", "조금 이따가!")
};
static const ScriptPage kSonaDone[] = {
    SP_T(CONS_SIOT, 1, "와! 물고기 두 마리! 연못이 다시 반짝여!"),
    SP_T(CONS_SIOT, 0, "물고기는 물고 물고... 그리고 우리처럼 조합되면 별빛이 된대. -2어를 잡으면 더 좋고!"),
    SP_T(CONS_SIOT, 1, "자, 내 별빛 조각! 꼭 나무에 돌려줘!")
};

static const ScriptPage kDotoIntro[] = {
    SP_T(CONS_DIGEUT, 1, "안녕! 나는 숲지기 도토리야. 숲 속에 나뭇가지랑 열매가 여기저기 떨어져 있어."),
    SP_T(CONS_DIGEUT, 0, "나무들이 별빛을 잃어서 잎이 힘없이 처졌어. 가지와 열매를 모아 주면 숲이 다시 기운을 낼 거야."),
    SP_C2(CONS_DIGEUT, 1, "나뭇가지와 열매를 세 개만 모아 줄래? 그럼 별빛 조각을 줄게!", DLG_DOTO_TALK, 0, "좋아!", "조금 이따가!")
};
static const ScriptPage kDotoDone[] = {
    SP_T(CONS_DIGEUT, 1, "우와! 세 개나 모았어! 냄새도 좋고 반짝이기도 해!"),
    SP_T(CONS_DIGEUT, 0, "작은 가지 하나도 모이면 큰 나무가 돼. 딱 조합이지!"),
    SP_T(CONS_DIGEUT, 1, "자, 내 별빛 조각! 꼭 나무에 돌려줘!")
};

/* ----- Chapter 3: 420 등대 복구 ----- */
static const ScriptPage kScriptCh3[] = {
    SP_T(CONS_TIEUT, 2, "어머나! 별빛 조각 세 개가 한곳에 모였어요! 보세요, 북쪽의 420 등대가 깜빡이고 있어요!"),
    SP_T(CONS_TIEUT, 0, "420 등대는 밤숲을 비추는 등불이에요. 그런데 전원 부품이 다 떨어져서 꺼질 것 같대요."),
    SP_T(CONS_TIEUT, 1, "서버실의 ㅋ 키보드에게 가 보세요. 분명 좋은 방법을 알 거예요!")
};
static const ScriptPage kKiIntro[] = {
    SP_T(CONS_KIEUK, 0, "삐빅! 서버실에 오신 걸 환영해요. 나는 기술자 키보드예요."),
    SP_T(CONS_KIEUK, 3, "420 등대가 꺼지려고 해요. 전원 부품 파워 코어가 없어서요."),
    SP_T(CONS_KIEUK, 0, "우리 서버실은 조합 4KB 메모리로 11,172글자를 다 그려요. 신기하죠? 그런데 등대는 4KB로는 안 돼요!"),
    SP_T(CONS_KIEUK, 1, "상점의 ㄴ 니은이가 새 파워 코어를 받아 뒀을 거예요. 한번 가 봐요!")
};
static const ScriptPage kShopPart[] = {
    SP_T(CONS_NIEUN, 1, "어서 오세요! 피클의 숲에서 제일 친절한 상점이에요!"),
    SP_T(CONS_NIEUN, 0, "아, 420 등대 파워 코어요? 마침 잘 왔어요! 소중히 다뤄 주세요!"),
    SP_T(CONS_NIEUN, 1, "여기요! 꼭 등대를 환하게 밝혀 주세요!")
};
static const ScriptPage kKiDeliver[] = {
    SP_T(CONS_KIEUK, 2, "앗! 그건 파워 코어! 빨리 등대에 달고 스위치만 올리면 돼요!"),
    SP_T(CONS_KIEUK, 1, "삐빅... 연결 확인! 정상이에요! 이제 420 등대 스위치를 올려 주세요!")
};
static const ScriptPage kLighthouseLit[] = {
    SP_T(-1, 0, "철컥! 420 등대가 환하게 빛났다. 별빛이 마을 곳곳으로 퍼져 나간다!"),
    SP_T(CONS_TIEUT, 1, "해냈어요! 420 등대가 켜졌어요! 이제 별빛 축제만 남았어요!")
};

/* ----- Chapter 4: 별빛 축제 준비 ----- */
static const ScriptPage kOmokIntro[] = {
    SP_T(CONS_IEUNG, 1, "오목조목! 나는 수수께끼 선생님 오목이야."),
    SP_T(CONS_IEUNG, 3, "사실... 나 오목은 0승 11패야. 이름만 오목이지! 흑흑."),
    SP_C2(CONS_IEUNG, 1, "그래서 수수께끼로 명예 회복 중이지! 별빛 축제 수수께끼 세 문제, 도전할래?", DLG_OMOK_TALK, 0, "도전!", "다음에!")
};
static const ScriptPage kQuizPass[] = {
    SP_T(CONS_IEUNG, 1, "정답! 오목조목! 수수께끼 통과! 이번엔 0승 11패가 아니야!"),
    SP_T(CONS_IEUNG, 1, "이제 축제 준비는 거의 끝났어요! 트래버에게 알려요!")
};
static const ScriptPage kQuizFail[] = {
    SP_T(CONS_IEUNG, 0, "앗, 세 문제 중 두 개는 맞혀야 해요! 한 번 더 도전해요!")
};

/* ----- Chapter 5: 조합의 별빛 축제 ----- */
static const ScriptPage kFestOpen[] = {
    SP_T(-1, 0, "촤르륵... 조합의 나무 아래로 별빛이 모여든다!"),
    SP_T(CONS_TIEUT, 1, "여러분, 조합의 별빛 축제가 시작됐어요! 우리의 자음을 하나씩 불러 봐요!"),
    SP_T(-1, 0, "14명의 피클에게 말을 걸어, 각자의 자음 노래를 모두 들어 보자!")
};
static const ScriptPage kFinale[] = {
    SP_T(-1, 0, "열네 글자가 모두 모이자, 조합의 나무가 환하게 빛났다!"),
    SP_T(CONS_TIEUT, 1, "우리는 다 만들지 않는다. 우리는 조합한다!"),
    SP_T(CONS_TIEUT, 1, "고마워요! 덕분에 피클의 숲의 별빛이 돌아왔어요!")
};

/* ----- chapter-reactive villager chat (index = chapter; 4/5 special) ----- */
static const char *const kChat[CONS_COUNT][7] = {
    { 0,
      "어? 처음 보는 얼굴! 트래버를 만나러 광장에 가 봐요!",
      "편지 왔어요! ...농담이고, 오늘은 소식이 없네요.",
      "420 등대가 깜빡이면 편지 배달도 편해져요!",
      0, 0, "편지 왔어요! 기역이 오늘도 배달 중이에요!" },
    { 0,
      "어서 오세요! ...앗, 아직 상점 문 안 열었어요!",
      "라임이 꽃을 찾고 있어요. 화단 구경 가 볼래요?",
      "좋은 물건이 들어오면 제일 먼저 알려 드릴게요!",
      0, 0, "어서 오세요! 오늘의 추천 상품은 우정이에요!" },
    { 0,
      "도토리는 숲의 작은 보물이에요! 트래버가 광장에서 기다려요.",
      "숲 속 반짝이는 곳에 나뭇가지와 열매가 있어요.",
      "420 등대가 켜지면 숲의 밤이 안전해져요!",
      0, 0, "도토리 하나 주워 갈래요? 아니면 그냥 구경해도 돼요!" },
    { 0,
      "꽃을 심고 싶으면 트래버를 먼저 만나요!",
      "화단에 씨앗을 심으면 꽃이 피어요!",
      "꽃들이 420 등대 불빛을 기다리고 있어요!",
      0, 0, "꽃밭이 환해요! 매일 아침에 물을 줘요." },
    { 0,
      "배고파요? 축제 때 딸기국을 끓여 줄게요!",
      "국물이 시원해요! 별빛 조각처럼 반짝이는 게 들어 있어요.",
      "등대가 꺼지면 국이 빨리 식는다고요!",
      0, 0, "냠냠! 오늘 메뉴는 별빛 딸기국이에요!" },
    { 0,
      "삐걱삐걱... 아직 고장 난 곳이 많아요. 트래버에게 물어봐요!",
      "꽃밭 울타리도 내가 만들었어요!",
      "420 등대 계단, 내가 튼튼하게 고쳐 뒀어요!",
      0, 0, "뚝딱뚝딱! 뭐 고칠 거 있어요? 없으면 쉬는 거예요!" },
    { 0,
      "연못에 그림자가 지나가요! 저게 뭘까요?",
      "연못에서 낚싯대를 써 보세요! 물고기가 기다려요.",
      "등대 불빛이 연못에 비치면 물고기가 신나요!",
      0, 0, "오늘 -2어가 꼬리만 보였다고요! 거짓말 아니에요!" },
    { 0,
      "오목조목! 첫 문제는 지금부터의 모험이에요!",
      "별빛 조각 세 개? 오목조목! 문제 낼 거리도 세 개네요!",
      "420 등대... 이름이 마음에 들어요! 420!",
      0, 0, "오목 한 판 둘래요? ...내가 0승 11패인 건 비밀이에요!" },
    { 0,
      "별빛 사라진 숲도 나쁘지 않지만... 반짝이면 더 좋아요!",
      "색을 조합하면 새 색이 돼요! 신기하죠?",
      "등대 불빛은 노란 물감을 제일 많이 쓴대요!",
      0, 0, "오늘 하늘색은 별빛 반, 노을 반! 제가 발랐어요." },
    { 0,
      "치읓치읓! 마음이 설레면 노래가 나와요!",
      "꽃이 피는 소리, 물고기 노는 소리... 다 음악이에요!",
      "등대가 켜질 때 딩동댕 소리를 제가 만들래요!",
      0, 0, "치읓치읓! 축제 노래를 매일 불러요. 들어 주세요!" },
    { 0,
      "삐빅! 서버실은 공사 중이에요. 조합 4KB로 완성할 거예요!",
      "조합 4KB면 11,172글자를 다 그릴 수 있어요. 신기하죠?",
      "서버실 점검 중이에요! 420 등대도 잘 부탁해요!",
      0, 0, "서버실 메모리 4KB, 남은 건 7바이트... 아직 쾌적해요!" },
    { 0,
      "어서 와요! 저기 조합의 나무 아래에서 기다릴게요!",
      "라임, 소나, 도토리를 도와주면 별빛 조각을 받을 수 있어요!",
      "420 등대는 북쪽 광장 위에 있어요!",
      0, 0, "우리는 다 만들지 않는다. 우리는 조합한다! 오늘도 좋은 하루예요." },
    { 0,
      "파도처럼 출렁! 연못 나룻배는 지금 운행 중지예요!",
      "옛날에는 -2어를 태우고 나룻배를 저었다는 전설이 있어요!",
      "420 등대 불빛이 물에 비치면 길이 두 배로 보여요!",
      0, 0, "출렁출렁! 나룻배 한 바퀴 돌래요? 아니면 그냥 노 저어요?" },
    { 0,
      "하하하! 웃으면 별빛도 반짝여요! 트래버가 기다려요!",
      "하하! 꽃 웃음, 물고기 웃음, 도토리 웃음! 다 웃어요!",
      "하하하! 420 등대가 켜지면 밤에도 웃을 수 있어요!",
      0, 0, "하하하! 오늘 웃음 100개 했어요! 같이 웃어요!" }
};

/* chapter 4 greeting: page 2 after "{name}님, 안녕! {cons_greet}" */
static const char *const kGreet2[CONS_COUNT] = {
    "축제 날 편지 14통을 다 썼어요. 모두에게 한 장씩!",
    "오늘만큼은 간식이 공짜! ...농담이에요, 반값!",
    "도토리 풍경을 광장에 걸었어요. 봤어요?",
    "꽃 화환을 조합의 나무에 둘러 놨어요!",
    "딸기국 축제 음식... 이상한가요? 맛있어요, 진짜!",
    "무대를 뚝딱 고쳤어요. 삐걱거리면 웃어 주세요!",
    "연못에 등불 띄울 준비 완료! -2어도 구경 온대요.",
    "수수께끼로 명예 회복 중이에요!",
    "별빛 색칠 현수막, 제일 자신 있어요!",
    "축제 노래 제목은 '조합의 별빛'! 들어 볼래요?",
    "등대 불빛이 서버실까지 들어와요. 따뜻해요.",
    "축제를 기다려요!",
    "나룻배에 종이 등불을 달았어요. 은은하죠?",
    "웃으면 복이 온다잖아요? 오늘은 별빛도 와요!"
};

/* chapter 5 letter-song lines around 조합의 나무 */
static const char *const kFest1[CONS_COUNT] = {
    "ㄱ! 기역은 우리 숲의 첫 글자! 편지의 첫인사 같은 글자예요!",
    "ㄴ! 니은은 하늘을 받치는 기둥처럼 든든한 글자예요!",
    "ㄷ! 디귿은 도토리처럼 동글동글 단단한 글자예요!",
    "ㄹ! 리을은 꽃길처럼 구불구불, 걷고 싶어지는 글자예요!",
    "ㅁ! 미음은 네모난 냄비! 따뜻한 국을 담는 글자예요!",
    "ㅂ! 비읍은 삐걱삐걱 무대 기둥! 축제를 받쳐 주는 글자예요!",
    "ㅅ! 시옷은 사람과 사람을 잇는 지붕 같은 글자예요!",
    "ㅇ! 이응은 동그란 별빛 고리! 오목 0승 11패도 이제 꿈이 아니야!",
    "ㅈ! 지읒은 반짝이는 별빛 붓터치 같은 글자예요!",
    "ㅊ! 치읓은 축제 노래의 높은 음표 같은 글자예요!",
    "ㅋ! 키읔은 420 등대의 깜빡이는 불빛 같은 글자예요!",
    "ㅌ! 티읕은 두 줄 기둥! 우리 모두의 길잡이 글자예요!",
    "ㅍ! 피읖은 나룻배 돛을 활짝 편 모양의 글자예요!",
    "ㅎ! 히읗은 웃는 두 눈과 동그란 입, 하하 글자예요!"
};
static const char *const kFest2[CONS_COUNT] = {
    "이제 모든 글자가 모였어요! 나무가 빛나기 시작했어요!",
    "자음 하나하나는 작아도, 조합하면 이렇게 환해진대요!",
    "도토리 하나, 가지 하나... 다 모여서 별빛이 됐어요!",
    "꽃처럼 우리도 모여서 피었어요! 정말 예뻐요!",
    "오늘 밤 딸기국은 별빛처럼 반짝여요! 같이 마셔요!",
    "무대가 반짝반짝! 삐걱거리지도 않아요! 하하!",
    "연못에 별빛이 가득해요! -2어도 인사하러 왔어요!",
    "오목조목! 오늘 밤이 내 인생 최고의 한 판이야!",
    "하늘에 별빛 물감을 칠했어요! 내가 제일 좋아하는 색!",
    "들어 보세요, 조합의 별빛 노래! 치읓치읓!",
    "420 등대 불빛이 서버실까지 닿았어요! 조합 4KB로 충분해요!",
    "우리는 다 만들지 않는다. 우리는 조합한다. 고마워요, 친구들!",
    "출렁출렁! 별빛 물결이 나룻배를 반겨 줘요!",
    "하하하! 별빛 축제, 정말 최고예요!"
};

/* ====================================================================== */
/*  ui rect helpers                                                        */
/* ====================================================================== */

void hud_btn_rect(int idx, int *x, int *y, int *w, int *h)
{
    if (x) *x = HUD_BTN_X0 + idx * (HUD_BTN_W + HUD_BTN_GAP);
    if (y) *y = HUD_BTN_Y;
    if (w) *w = HUD_BTN_W;
    if (h) *h = HUD_BTN_H;
}

void title_btn_rect(int idx, int *x, int *y, int *w, int *h)
{
    switch (idx) {
        case 0: if (x) *x = TI_NEW_X;  if (y) *y = TI_NEW_Y;  if (w) *w = TI_NEW_W;  if (h) *h = TI_NEW_H;  break; /* fits one line */
        case 1: if (x) *x = TI_CONT_X; if (y) *y = TI_CONT_Y; if (w) *w = TI_CONT_W; if (h) *h = TI_CONT_H; break;
        default: if (x) *x = TI_SND_X; if (y) *y = TI_SND_Y;  if (w) *w = TI_SND_W;  if (h) *h = TI_SND_H;  break;
    }
}

void dex_cell_rect(int idx, int *x, int *y, int *w, int *h)
{
    int row = idx / 2, col = idx % 2;
    if (x) *x = col ? DEX_COL1_X : DEX_COL0_X;
    if (y) *y = DEX_ROW_Y0 + row * DEX_CELL_H;
    if (w) *w = DEX_CELL_W;
    if (h) *h = DEX_CELL_H;
}

void furn_slot_rect(int idx, int *x, int *y, int *w, int *h)
{
    int col = idx % 2, row = idx / 2;
    if (x) *x = HOUSE_SLOT_X0 + col * HOUSE_SLOT_DX;
    if (y) *y = HOUSE_SLOT_Y0 + row * HOUSE_SLOT_DY;
    if (w) *w = HOUSE_SLOT_W;
    if (h) *h = HOUSE_SLOT_H;
}

void picker_tile_rect(int idx, int *x, int *y, int *w, int *h)
{
    int col = idx % PICKER_COLS, row = idx / PICKER_COLS;
    if (x) *x = PICKER_TILE_X0 + col * (PICKER_TILE_W + PICKER_TILE_GX);
    if (y) *y = PICKER_TILE_Y0 + row * (PICKER_TILE_H + PICKER_TILE_GY);
    if (w) *w = PICKER_TILE_W;
    if (h) *h = PICKER_TILE_H;
}

void picker_ctrl_rect(int idx, int *x, int *y, int *w, int *h)
{
    if (x) *x = PICKER_CTRL_X0 + idx * (PICKER_CTRL_W + PICKER_CTRL_GX);
    if (y) *y = PICKER_CTRL_Y;
    if (w) *w = PICKER_CTRL_W;
    if (h) *h = PICKER_CTRL_H;
}

static const char *const kPickerNameTiles[20] = {
    "가", "나", "다", "라", "마",
    "바", "사", "아", "자", "차",
    "카", "타", "파", "하", "은",
    "우", "민", "서", "준", "별"
};
static const char *const kPickerTownTiles[20] = {
    "피", "클", "의", "숲", "빈칸",
    "4", "2", "0", "마", "을",
    "조", "합", "민", "트", "별",
    "빛", "도", "토", "리", "솔"
};
static const char *const kPickerCtrls[3] = { "지우기", "완료", "취소" };

const char *picker_tile_label(int for_kind, int idx)
{
    if (idx < 0 || idx >= 20) return 0;
    return for_kind == 0 ? kPickerNameTiles[idx] : kPickerTownTiles[idx];
}

const char *picker_ctrl_label(int idx)
{
    if (idx < 0 || idx >= 3) return 0;
    return kPickerCtrls[idx];
}

void dlg_btn_rect(int n, int idx, int *x, int *y, int *w, int *h)
{
    int bh, gap, total, y0;
    if (n < 1) n = 1;
    if (n > DLG_MAX_CHOICE) n = DLG_MAX_CHOICE;
    bh = (n == 1) ? 30 : (n == 2 ? 24 : (n == 3 ? 17 : 14));
    gap = (n >= 4) ? 2 : (n == 2 ? 4 : 3);
    total = n * bh + (n - 1) * gap;
    y0 = 186 - total;
    if (x) *x = DLG_BTN_X;
    if (y) *y = y0 + idx * (bh + gap);
    if (w) *w = DLG_BTN_W;
    if (h) *h = bh;
}

/* ====================================================================== */
/*  rng / sfx / particles / toast                                          */
/* ====================================================================== */

static uint32_t rng_next(Game *g)
{
    uint32_t x = g->rng;
    if (x == 0) x = 0x4200C0DEu;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g->rng = x;
    return x;
}

static void sfx_emit(Game *g, int id)
{
    if (g->sfx_n < (int)sizeof(g->sfx)) g->sfx[g->sfx_n++] = (uint8_t)id;
}

void game_toast(Game *g, const char *text)
{
    s_copy(g->toast, sizeof(g->toast), text);
    g->toast_frames = 170;
}

void game_set_banner(Game *g, const char *text)
{
    s_copy(g->chapter_banner, sizeof(g->chapter_banner), text);
    g->chapter_banner_frames = 170;
}

void game_add_particle(Game *g, int x, int y, int vx, int vy, int life, int col, int kind)
{
    Particle *p;
    if (g->part_n >= PART_MAX) return;
    p = &g->parts[g->part_n++];
    p->x = x; p->y = y; p->vx = vx; p->vy = vy; p->life = life; p->col = col; p->kind = kind;
}

static void burst_particles(Game *g, int wx, int wy, int n, int speed, int col, int kind)
{
    int i;
    for (i = 0; i < n; i++) {
        int ang = (int)(rng_next(g) % 360);
        int sp = 1 + (int)(rng_next(g) % (uint32_t)speed);
        /* crude circle table: cos/sin via 16-direction approximation */
        static const int8_t dx8[16] = { 100, 92, 71, 38, 0, -38, -71, -92, -100, -92, -71, -38, 0, 38, 71, 92 };
        static const int8_t dy8[16] = { 0, 38, 71, 92, 100, 92, 71, 38, 0, -38, -71, -92, -100, -92, -71, -38 };
        int k = (ang * 16) / 360;
        int c = i % 3 == 0 ? col : (col == RGB8(255, 214, 90) ? RGB8(255, 170, 220) : RGB8(140, 230, 255));
        game_add_particle(g, wx, wy, (dx8[k] * sp) / 50, (dy8[k] * sp) / 50, 30 + (int)(rng_next(g) % 30), c, kind);
    }
}

static void update_particles(Game *g)
{
    int i = 0;
    while (i < g->part_n) {
        Particle *p = &g->parts[i];
        p->x += p->vx;
        p->y += p->vy;
        if (p->kind == 1) p->vy += 1;
        p->life--;
        if (p->life <= 0) {
            g->parts[i] = g->parts[g->part_n - 1];
            g->part_n--;
        } else i++;
    }
}

/* ====================================================================== */
/*  forward declarations of story internals                                */
/* ====================================================================== */

static void story_dialogue_done(Game *g, int action, int arg);
static void story_dialogue_choice(Game *g, int action, int arg, int idx, const char *chosen);
static void arrival_ask_name(Game *g);
static void arrival_ask_town(Game *g);
static void arrival_after_name(Game *g);
static void arrival_after_town(Game *g);
static void arrival_welcome(Game *g);
static void enter_world(Game *g);
static void start_ch3(Game *g);
static void start_ch4(Game *g);
static void start_finale(Game *g);
static void picker_open(Game *g, int for_kind);
static void quiz_show(Game *g, int qidx);
static void quiz_feedback(Game *g, int q, int correct);
static void quiz_finish(Game *g);
static void fish_start(Game *g);
static void fish_update(Game *g, const GameInput *in);
static void house_slot_action(Game *g, int i);
static void open_bag(Game *g);
static void open_dex(Game *g);
static void trigger_gold_glow(Game *g);

/* ====================================================================== */
/*  dialogue helpers                                                       */
/* ====================================================================== */

static void dlg_load_page(Game *g)
{
    Dialogue *d = &g->dlg;
    const ScriptPage *pg = &d->script[d->script_idx];
    int i;
    d->speaker = pg->speaker;
    d->expr = pg->expr;
    if (pg->speaker >= 0 && pg->speaker < CONS_COUNT) s_copy(d->name, sizeof(d->name), cons_name[pg->speaker]);
    else s_copy(d->name, sizeof(d->name), "이야기");
    s_copy(d->text, sizeof(d->text), pg->text);
    d->text_len = utf8_cps(d->text);
    d->shown = 0;
    d->nchoice = pg->nchoice;
    d->sel = 0;
    for (i = 0; i < DLG_MAX_CHOICE; i++) d->choice[i][0] = 0;
    for (i = 0; i < pg->nchoice && i < 3; i++) s_copy(d->choice[i], DLG_CHOICE_CAP, pg->choice[i]);
    d->action = pg->action;
    d->arg = pg->arg;
    d->active = 1;
    if (g->state == ST_PLAY || g->state == ST_ARRIVAL) g->bot_mode = BOT_DIALOGUE;
}

void game_start_dialogue(Game *g, int speaker, int expr, const char *text, int action, int arg)
{
    Dialogue *d = &g->dlg;
    memset(d, 0, sizeof(*d));
    d->active = 1;
    d->speaker = speaker;
    d->expr = expr;
    if (speaker >= 0 && speaker < CONS_COUNT) s_copy(d->name, sizeof(d->name), cons_name[speaker]);
    else s_copy(d->name, sizeof(d->name), "이야기");
    s_copy(d->text, sizeof(d->text), text);
    d->text_len = utf8_cps(d->text);
    d->action = action;
    d->arg = arg;
    if (g->state == ST_PLAY || g->state == ST_ARRIVAL) g->bot_mode = BOT_DIALOGUE;
}

void game_start_script(Game *g, const ScriptPage *pages, int n, int end_action, int end_arg)
{
    Dialogue *d = &g->dlg;
    memset(d, 0, sizeof(*d));
    d->script = pages;
    d->script_len = n;
    d->script_idx = 0;
    d->script_end_action = end_action;
    d->script_end_arg = end_arg;
    if (n > 0) dlg_load_page(g);
}

void dlg_add_choice(Game *g, const char *label)
{
    Dialogue *d = &g->dlg;
    if (d->nchoice >= DLG_MAX_CHOICE) return;
    s_copy(d->choice[d->nchoice], DLG_CHOICE_CAP, label);
    d->nchoice++;
}

void dlg_script_advance(Game *g)
{
    Dialogue *d = &g->dlg;
    if (!d->script) {
        d->active = 0;
        if (g->bot_mode == BOT_DIALOGUE) g->bot_mode = BOT_HUD;
        return;
    }
    if (d->script_idx + 1 < d->script_len) {
        d->script_idx++;
        dlg_load_page(g);
        return;
    }
    {
        int ea = d->script_end_action;
        int eg = d->script_end_arg;
        d->script = 0;
        d->script_len = 0;
        d->active = 0;
        if (g->bot_mode == BOT_DIALOGUE) g->bot_mode = BOT_HUD;
        story_dialogue_done(g, ea, eg);
    }
}


/* ====================================================================== */
/*  dialogue flow                                                          */
/* ====================================================================== */

static void dlg_finish_page(Game *g)
{
    Dialogue *d = &g->dlg;
    if (d->script) { dlg_script_advance(g); return; }
    {
        int act = d->action, arg = d->arg;
        d->active = 0;
        if (g->bot_mode == BOT_DIALOGUE) g->bot_mode = BOT_HUD;
        story_dialogue_done(g, act, arg);
    }
}

static void dlg_choose(Game *g, int idx)
{
    Dialogue *d = &g->dlg;
    int act, arg;
    char chosen[DLG_CHOICE_CAP];
    if (idx < 0 || idx >= d->nchoice) return;
    act = d->action; arg = d->arg;
    s_copy(chosen, sizeof(chosen), d->choice[idx]);
    d->active = 0;
    if (g->bot_mode == BOT_DIALOGUE) g->bot_mode = BOT_HUD;
    sfx_emit(g, SFX_CLICK);
    story_dialogue_choice(g, act, arg, idx, chosen);
}

static void dlg_confirm(Game *g)
{
    Dialogue *d = &g->dlg;
    if (!d->active) return;
    if (d->shown < d->text_len) { d->shown = d->text_len; return; }
    if (d->nchoice <= 0) dlg_finish_page(g);
    else dlg_choose(g, d->sel);
}

static void dialogue_update(Game *g, const GameInput *in)
{
    Dialogue *d = &g->dlg;
    if (!d->active) { if (g->bot_mode == BOT_DIALOGUE) g->bot_mode = BOT_HUD; return; }
    if (d->shown < d->text_len) {
        if ((g->frames & 1) == 0) {
            d->shown++;
            if ((d->shown & 3) == 1) sfx_emit(g, SFX_TALK);
        }
    }
    if (d->shown >= d->text_len && d->nchoice > 1) {
        if (in->keys_down & GK_UP) { d->sel = (d->sel + d->nchoice - 1) % d->nchoice; sfx_emit(g, SFX_CLICK); }
        if (in->keys_down & GK_DOWN) { d->sel = (d->sel + 1) % d->nchoice; sfx_emit(g, SFX_CLICK); }
    }
    if (in->keys_down & GK_A) dlg_confirm(g);
    if (in->touch_down) {
        if (d->shown < d->text_len) { d->shown = d->text_len; return; }
        if (d->nchoice <= 0) { dlg_confirm(g); return; }
        {
            int i;
            for (i = 0; i < d->nchoice; i++) {
                int rx, ry, rw, rh;
                dlg_btn_rect(d->nchoice, i, &rx, &ry, &rw, &rh);
                if (in->tx >= rx && in->tx < rx + rw && in->ty >= ry && in->ty < ry + rh) {
                    dlg_choose(g, i);
                    return;
                }
            }
        }
    }
}

/* ====================================================================== */
/*  arrival cutscene (forest bus intro)                                    */
/* ====================================================================== */

static void arrival_ask_name(Game *g)
{
    static const char *const defs[3] = { "권은우", "권팝", "트래버" };
    int i, k, n = 0;
    game_start_dialogue(g, CONS_TIEUT, 1,
        "안녕하세요! 피클의 숲으로 가는 막차예요. 혹시 이름이 뭐예요?",
        DLG_ARRIVE_NAME, 0);
    if (g->pet.linked && g->pet.owner_set && g->pet.owner[0]) {
        char own[24];
        int L;
        s_copy(own, sizeof(own), g->pet.owner);
        L = str_len(own);
        if (L >= 3 && (unsigned char)own[L - 3] == 0xEB &&
            (unsigned char)own[L - 2] == 0x8B && (unsigned char)own[L - 1] == 0x98)
            own[L - 3] = 0;
        if (own[0] && n < 3) { dlg_add_choice(g, own); n++; }
    }
    for (i = 0; i < 3 && n < 3; i++) {
        int dup = 0;
        for (k = 0; k < n; k++)
            if (strcmp(g->dlg.choice[k], defs[i]) == 0) dup = 1;
        if (dup) continue;
        dlg_add_choice(g, defs[i]);
        n++;
    }
    dlg_add_choice(g, "직접 입력");
}

static void arrival_after_name(Game *g)
{
    char buf[256];
    s_copy(buf, sizeof(buf), g->player_name);
    s_cat(buf, sizeof(buf), "님! 멋진 이름이네요. 우리 마을은 뭐라고 부를까요?");
    game_start_dialogue(g, CONS_TIEUT, 1, buf, DLG_ARRIVE_TOWN, 0);
    dlg_add_choice(g, "피클의 숲");
    dlg_add_choice(g, "420 마을");
    dlg_add_choice(g, "조합의 숲");
    dlg_add_choice(g, "직접 입력");
}

static void arrival_ask_town(Game *g)
{
    arrival_after_name(g);
}

static void arrival_after_town(Game *g)
{
    game_start_dialogue(g, CONS_TIEUT, 1,
        "마지막으로, 어떤 색 모자가 마음에 드세요?",
        DLG_ARRIVE_COLOR, 0);
    dlg_add_choice(g, player_color_name[PC_MINT]);
    dlg_add_choice(g, player_color_name[PC_SKY]);
    dlg_add_choice(g, player_color_name[PC_PINK]);
    dlg_add_choice(g, player_color_name[PC_GOLD]);
}

static void arrival_welcome(Game *g)
{
    char buf[256];
    s_copy(buf, sizeof(buf), g->player_name);
    s_cat(buf, sizeof(buf), "님, ");
    s_cat(buf, sizeof(buf), g->town_name);
    s_cat(buf, sizeof(buf), "에 어서 오세요! 모자도 참 잘 어울려요. 곧 도착해요!");
    game_start_dialogue(g, CONS_TIEUT, 1, buf, DLG_ARRIVE_WELCOME, 0);
}

/* the inline picker (custom name / town grid) */
static void picker_open(Game *g, int for_kind)
{
    g->bot_mode = BOT_PICKER;
    g->picker_for = for_kind;
    g->picker_sel = 0;
    g->picker_buf[0] = 0;
    g->picker_len = 0;
    sfx_emit(g, SFX_OPEN);
}

static void picker_apply(Game *g)
{
    int f = g->picker_for;
    if (f == 0) s_copy(g->player_name, sizeof(g->player_name), g->picker_buf);
    else s_copy(g->town_name, sizeof(g->town_name), g->picker_buf);
    g->bot_mode = BOT_DIALOGUE;
    g->dlg.active = 0;
    if (f == 0) arrival_after_name(g);
    else arrival_after_town(g);
}

static void picker_cancel(Game *g)
{
    int f = g->picker_for;
    g->bot_mode = BOT_DIALOGUE;
    g->dlg.active = 0;
    if (f == 0) arrival_ask_name(g);
    else arrival_ask_town(g);
}

static void picker_activate(Game *g, int item)
{
    if (item >= 0 && item < 20) {
        const char *lab = picker_tile_label(g->picker_for, item);
        if (!lab || !lab[0]) return;
        if (g->picker_len >= 6) { sfx_emit(g, SFX_ERROR); return; }
        if (strcmp(lab, "빈칸") == 0) s_cat(g->picker_buf, sizeof(g->picker_buf), " ");
        else s_cat(g->picker_buf, sizeof(g->picker_buf), lab);
        g->picker_len = utf8_cps(g->picker_buf);
        sfx_emit(g, SFX_CLICK);
    } else if (item == 20) {
        if (g->picker_len > 0) {
            int L = str_len(g->picker_buf);
            while (L > 0) {
                L--;
                if (((unsigned char)g->picker_buf[L] & 0xC0u) != 0x80u) break;
            }
            g->picker_buf[L] = 0;
            g->picker_len = utf8_cps(g->picker_buf);
            sfx_emit(g, SFX_CLICK);
        }
    } else if (item == 21) {
        if (g->picker_len <= 0) { sfx_emit(g, SFX_ERROR); return; }
        sfx_emit(g, SFX_CHIME);
        picker_apply(g);
    } else if (item == 22) {
        sfx_emit(g, SFX_CLICK);
        picker_cancel(g);
    }
}

static void picker_update(Game *g, const GameInput *in)
{
    if (in->keys_down & GK_RIGHT) { if (g->picker_sel % 5 < 4) g->picker_sel++; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_LEFT)  { if (g->picker_sel % 5 > 0) g->picker_sel--; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_DOWN)  { if (g->picker_sel / 5 < 4) g->picker_sel += 5; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_UP)    { if (g->picker_sel / 5 > 0) g->picker_sel -= 5; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_B) { picker_cancel(g); return; }
    if (in->keys_down & GK_A) {
        int sel = g->picker_sel;
        if (sel < 20) picker_activate(g, sel);
        else {
            int col = sel % 5;
            if (col == 0) picker_activate(g, 20);
            else if (col == 2) picker_activate(g, 21);
            else if (col == 4) picker_activate(g, 22);
        }
        return;
    }
    if (in->touch_down) {
        int i;
        for (i = 0; i < 20; i++) {
            int rx, ry, rw, rh;
            picker_tile_rect(i, &rx, &ry, &rw, &rh);
            if (in->tx >= rx && in->tx < rx + rw && in->ty >= ry && in->ty < ry + rh) {
                picker_activate(g, i);
                return;
            }
        }
        for (i = 0; i < 3; i++) {
            int rx, ry, rw, rh;
            picker_ctrl_rect(i, &rx, &ry, &rw, &rh);
            if (in->tx >= rx && in->tx < rx + rw && in->ty >= ry && in->ty < ry + rh) {
                picker_activate(g, 20 + i);
                return;
            }
        }
    }
}

/* ====================================================================== */
/*  chapter transitions / festival / credits                               */
/* ====================================================================== */

static void start_ch3(Game *g)
{
    g->chapter = 3;
    game_set_banner(g, chapter_titles[3]);
    game_toast(g, "별빛 조각 3개를 모두 모았다!");
    sfx_emit(g, SFX_CHAPTER);
    burst_particles(g, g->px, g->py - 14, 9, 18, RGB8(255, 230, 140), 0);
    g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
    game_start_script(g, kScriptCh3, SCRIPT_LEN(kScriptCh3), DLG_NONE, 0);
}

static void start_ch4(Game *g)
{
    g->flags |= F_LIGHT_LIT;
    g->chapter = 4;
    if (g->cheer < 100) g->cheer = clampi(g->cheer + 10, 0, CHEER_MAX);
    game_set_banner(g, chapter_titles[4]);
    game_toast(g, "420 등대가 번쩍! 별빛이 돌아왔어요!");
    sfx_emit(g, SFX_CHAPTER);
    burst_particles(g, 192, 44, 12, 26, RGB8(255, 232, 120), 0);
    g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
}

void game_start_festival(Game *g)
{
    g->chapter = 5;
    g->festival_frames = 0;
    g->fest_mask = 0;
    g->finale_started = 0;
    g->day_time = DAY_NIGHT;
    if (g->cheer < 80) g->cheer = 80;
    game_set_banner(g, chapter_titles[5]);
    game_toast(g, "조합의 별빛 축제가 시작됐어요!");
    sfx_emit(g, SFX_CHAPTER);
    burst_particles(g, 192, 110, 14, 28, RGB8(255, 214, 90), 1);
    g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
    game_start_script(g, kFestOpen, SCRIPT_LEN(kFestOpen), DLG_NONE, 0);
}

static void start_finale(Game *g)
{
    if (g->finale_started) return;
    g->finale_started = 1;
    g->fest_mask = 0x3FFF;
    g->bot_mode = BOT_HUD;
    g->dlg.active = 0;
    sfx_emit(g, SFX_FIREWORK);
    burst_particles(g, 192, 96, 16, 34, RGB8(255, 214, 90), 1);
    burst_particles(g, 150, 70, 10, 26, RGB8(255, 150, 220), 1);
    burst_particles(g, 236, 76, 10, 26, RGB8(140, 230, 255), 1);
    game_start_script(g, kFinale, SCRIPT_LEN(kFinale), DLG_FINALE, 0);
}

void game_start_credits(Game *g)
{
    g->dlg.active = 0;
    g->dlg.script = 0;
    g->finale_started = 1;
    g->bot_mode = BOT_CREDITS;
    g->credits_timer = 0;
    sfx_emit(g, SFX_CHAPTER);
}

void game_finish_credits(Game *g)
{
    g->chapter = CHAPTER_FREE;
    g->flags |= F_ENDING_SEEN;
    g->bot_mode = BOT_HUD;
    g->credits_timer = 0;
    g->dlg.active = 0;
    game_set_banner(g, chapter_titles[6]);
    game_toast(g, "이제 피클의 숲을 자유롭게 즐겨요!");
    sfx_emit(g, SFX_CHAPTER);
    g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
}

static void trigger_gold_glow(Game *g)
{
    g->flags |= F_GOLD_UNLOCKED | F_GOLD_GLOW;
    g->gold_glow_frames = 900;
    game_toast(g, "황금 420 별빛이 번쩍!");
    sfx_emit(g, SFX_GOLD);
    burst_particles(g, 192, 40, 12, 24, RGB8(255, 220, 80), 2);
    g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
}

/* ====================================================================== */
/*  chapter 2 helpers                                                      */
/* ====================================================================== */

static int count_planted(const Game *g)
{
    int i, n = 0;
    for (i = 0; i < BED_COUNT; i++) if (g->flower_state[i] >= 1) n++;
    return n;
}

static int count_gathered(const Game *g)
{
    int i, n = 0;
    for (i = 0; i < GATHER_COUNT; i++) if (g->gather_mask & (1 << i)) n++;
    return n;
}

static void complete_quest_shard(Game *g, uint32_t done_bit, uint32_t active_bit, const char *toast, int give_shard)
{
    g->flags &= ~active_bit;
    g->flags |= done_bit;
    if (give_shard && g->shards < CAP_SHARDS) g->shards++;
    g->cheer = clampi(g->cheer + 10, 0, CHEER_MAX);
    game_toast(g, toast);
    sfx_emit(g, SFX_CHIME);
    burst_particles(g, g->px, g->py - 12, 8, 16, RGB8(255, 230, 140), 0);
    g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
}

/* ====================================================================== */
/*  quiz (ㅇ 오목이)                                                        */
/* ====================================================================== */

static void quiz_show(Game *g, int qidx)
{
    int i;
    if (qidx < 0) qidx = 0;
    if (qidx > 2) qidx = 2;
    game_start_dialogue(g, CONS_IEUNG, 1, quiz_q[qidx], DLG_QUIZ_Q, qidx);
    for (i = 0; i < 3; i++) dlg_add_choice(g, quiz_opt[qidx][i]);
}

static void quiz_feedback(Game *g, int q, int correct)
{
    game_start_dialogue(g, CONS_IEUNG, correct ? 1 : 0,
        correct ? "정답! 오목조목! 정말 똑똑하네요!"
                : "앗, 아쉬워요! 정답은 다른 거였어요. 다음 문제!",
        DLG_QUIZ_CONT, q + 1);
}

static void quiz_finish(Game *g)
{
    if (g->quiz_correct >= 2) {
        game_start_script(g, kQuizPass, SCRIPT_LEN(kQuizPass), DLG_QUIZ_RESULT, 1);
    } else {
        game_start_script(g, kQuizFail, SCRIPT_LEN(kQuizFail), DLG_QUIZ_RESULT, 0);
    }
}

/* ====================================================================== */
/*  talk                                                                   */
/* ====================================================================== */

void game_talk_to(Game *g, int c)
{
    char buf[256];
    if (c < 0 || c >= CONS_COUNT) return;
    g->met_mask |= (uint16_t)(1u << c);
    if (g->friendship[c] < 5) g->friendship[c]++;

    /* ---------- Chapter 1: 도착 ---------- */
    if (g->chapter == 1) {
        if (c == CONS_TIEUT) {
            s_copy(buf, sizeof(buf), g->player_name);
            s_cat(buf, sizeof(buf), "님! 드디어 오셨어요! 여기가 ");
            s_cat(buf, sizeof(buf), g->town_name);
            s_cat(buf, sizeof(buf), ", 피클의 숲 광장이에요.");
            game_start_dialogue(g, CONS_TIEUT, 1, buf, DLG_CH1_INTRO, 0);
        } else {
            game_start_dialogue(g, c, 1, kChat[c][1], DLG_VILLAGER_TALK, c);
        }
        return;
    }

    /* ---------- Chapter 2: 세 개의 조각 ---------- */
    if (g->chapter == 2) {
        if (c == CONS_RIEUL) {
            if (g->flags & F_QF_DONE) { game_start_dialogue(g, c, 1, kChat[c][6], DLG_VILLAGER_TALK, c); return; }
            if (!(g->flags & F_QF_ACTIVE)) { game_start_script(g, kLimeIntro, SCRIPT_LEN(kLimeIntro), DLG_NONE, 0); return; }
            if (g->quest_flower >= BED_COUNT) { game_start_script(g, kLimeDone, SCRIPT_LEN(kLimeDone), DLG_LIME_TALK, 1); return; }
            s_copy(buf, sizeof(buf), "화단에 씨앗을 심으면 돼! (");
            s_cat_int(buf, sizeof(buf), g->quest_flower);
            s_cat(buf, sizeof(buf), "/3 송이)");
            game_start_dialogue(g, c, 0, buf, DLG_VILLAGER_TALK, c);
            return;
        }
        if (c == CONS_SIOT) {
            if (g->flags & F_QS_DONE) { game_start_dialogue(g, c, 1, kChat[c][6], DLG_VILLAGER_TALK, c); return; }
            if (!(g->flags & F_QS_ACTIVE)) { game_start_script(g, kSonaIntro, SCRIPT_LEN(kSonaIntro), DLG_NONE, 0); return; }
            if (g->quest_fish >= 2) { game_start_script(g, kSonaDone, SCRIPT_LEN(kSonaDone), DLG_SONA_TALK, 1); return; }
            s_copy(buf, sizeof(buf), "연못 옆에서 낚싯대를 쓰면 돼! (");
            s_cat_int(buf, sizeof(buf), g->quest_fish);
            s_cat(buf, sizeof(buf), "/2마리)");
            game_start_dialogue(g, c, 0, buf, DLG_VILLAGER_TALK, c);
            return;
        }
        if (c == CONS_DIGEUT) {
            if (g->flags & F_QD_DONE) { game_start_dialogue(g, c, 1, kChat[c][6], DLG_VILLAGER_TALK, c); return; }
            if (!(g->flags & F_QD_ACTIVE)) { game_start_script(g, kDotoIntro, SCRIPT_LEN(kDotoIntro), DLG_NONE, 0); return; }
            if (g->quest_gather >= 3) { game_start_script(g, kDotoDone, SCRIPT_LEN(kDotoDone), DLG_DOTO_TALK, 1); return; }
            s_copy(buf, sizeof(buf), "숲 속 반짝이는 곳을 찾아봐! (");
            s_cat_int(buf, sizeof(buf), g->quest_gather);
            s_cat(buf, sizeof(buf), "/3개)");
            game_start_dialogue(g, c, 0, buf, DLG_VILLAGER_TALK, c);
            return;
        }
        game_start_dialogue(g, c, 0, kChat[c][2], DLG_VILLAGER_TALK, c);
        return;
    }

    /* ---------- Chapter 3: 420 등대 복구 ---------- */
    if (g->chapter == 3) {
        if (c == CONS_KIEUK) {
            if (g->flags & F_PART_GIVEN) {
                game_start_dialogue(g, c, 1, "등대 스위치만 올리면 돼요! 420 등대는 북쪽 광장 위에 있어요!", DLG_VILLAGER_TALK, c);
            } else if (g->flags & F_HAS_PART) {
                game_start_script(g, kKiDeliver, SCRIPT_LEN(kKiDeliver), DLG_KI_TALK, 1);
            } else {
                game_start_script(g, kKiIntro, SCRIPT_LEN(kKiIntro), DLG_NONE, 0);
            }
            return;
        }
        if (c == CONS_NIEUN) {
            if (!(g->flags & F_HAS_PART) && !(g->flags & F_PART_GIVEN)) {
                game_start_script(g, kShopPart, SCRIPT_LEN(kShopPart), DLG_SHOP_TALK, 1);
            } else {
                game_start_dialogue(g, c, 0, kChat[c][3], DLG_VILLAGER_TALK, c);
            }
            return;
        }
        if (c == CONS_TIEUT) {
            game_start_dialogue(g, c, 0, kChat[c][3], DLG_VILLAGER_TALK, c);
            return;
        }
        game_start_dialogue(g, c, 0, kChat[c][3], DLG_VILLAGER_TALK, c);
        return;
    }

    /* ---------- Chapter 4: 별빛 축제 준비 ---------- */
    if (g->chapter == 4) {
        if (c == CONS_IEUNG) {
            if (g->flags & F_QUIZ_DONE) {
                game_start_dialogue(g, c, 1, "수수께끼 통과! 축제가 정말 기대돼요!", DLG_VILLAGER_TALK, c);
            } else {
                game_start_script(g, kOmokIntro, SCRIPT_LEN(kOmokIntro), DLG_NONE, 0);
            }
            return;
        }
        if (c == CONS_TIEUT) {
            if (greet_count(g) >= GREET_NEED && (g->flags & F_QUIZ_DONE)) {
                game_start_dialogue(g, c, 1,
                    "별빛 조각도, 420 등대도, 친구들의 인사도 모두 모였어요! 지금부터 조합의 별빛 축제를 시작할까요?",
                    DLG_TRAVER_FEST, 0);
                dlg_add_choice(g, "축제 시작!");
                dlg_add_choice(g, "잠깐만!");
            } else if (greet_count(g) >= GREET_NEED) {
                game_start_dialogue(g, c, 0, "인사는 다 됐어요! 이제 ㅇ 오목이의 수수께끼만 남았어요!", DLG_VILLAGER_TALK, c);
            } else if (g->flags & F_QUIZ_DONE) {
                s_copy(buf, sizeof(buf), "수수께끼도 통과했어요! 이제 친구들에게 인사해요! (");
                s_cat_int(buf, sizeof(buf), greet_count(g));
                s_cat(buf, sizeof(buf), "/6)");
                game_start_dialogue(g, c, 0, buf, DLG_VILLAGER_TALK, c);
            } else {
                s_copy(buf, sizeof(buf), "친구들에게 인사하고(");
                s_cat_int(buf, sizeof(buf), greet_count(g));
                s_cat(buf, sizeof(buf), "/6), ㅇ 오목이의 수수께끼도 풀어 봐요!");
                game_start_dialogue(g, c, 0, buf, DLG_VILLAGER_TALK, c);
            }
            return;
        }
        if (!(g->greet_mask & (1u << c))) {
            g->greet_mask |= (uint16_t)(1u << c);
            g->cheer = clampi(g->cheer + 8, 0, CHEER_MAX);
            sfx_emit(g, SFX_CHIME);
            g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
            s_copy(buf, sizeof(buf), g->player_name);
            s_cat(buf, sizeof(buf), "님, 안녕! ");
            s_cat(buf, sizeof(buf), cons_greet[c]);
            game_start_dialogue(g, c, 1, buf, DLG_GREET_PAGE2, c);
        } else {
            game_start_dialogue(g, c, 0, kGreet2[c], DLG_VILLAGER_TALK, c);
        }
        return;
    }

    /* ---------- Chapter 5: 조합의 별빛 축제 ---------- */
    if (g->chapter == 5) {
        if (!(g->fest_mask & (1 << c))) {
            g->fest_mask |= (1 << c);
            g->cheer = CHEER_MAX;
            game_start_dialogue(g, c, 1, kFest1[c], DLG_FEST_PAGE2, c);
        } else {
            game_start_dialogue(g, c, 1, kFest2[c], DLG_VILLAGER_TALK, c);
        }
        return;
    }

    /* ---------- Free play ---------- */
    if (c == CONS_IEUNG) {
        game_start_dialogue(g, c, 1, kChat[c][6], DLG_VILLAGER_TALK, c);
    } else {
        game_start_dialogue(g, c, 1, kChat[c][6], DLG_VILLAGER_TALK, c);
    }
}

int greet_count(const Game *g)
{
    int i, n = 0;
    for (i = 0; i < CONS_COUNT; i++) if (g->greet_mask & (1u << i)) n++;
    return n;
}

/* ====================================================================== */
/*  dialogue done / choice handlers                                        */
/* ====================================================================== */

static void story_dialogue_choice(Game *g, int action, int arg, int idx, const char *chosen)
{
    (void)arg;
    switch (action) {
        case DLG_ARRIVE_NAME:
            if (strcmp(chosen, "직접 입력") == 0) picker_open(g, 0);
            else { s_copy(g->player_name, sizeof(g->player_name), chosen); arrival_after_name(g); }
            break;
        case DLG_ARRIVE_TOWN:
            if (strcmp(chosen, "직접 입력") == 0) picker_open(g, 1);
            else { s_copy(g->town_name, sizeof(g->town_name), chosen); arrival_after_town(g); }
            break;
        case DLG_ARRIVE_COLOR:
            if (idx >= 0 && idx < PC_COUNT) g->player_color = idx;
            arrival_welcome(g);
            break;
        case DLG_CH1_WELCOME:
            g->flags |= F_HAS_AXE | F_HAS_ROD;
            g->seeds = SEEDS_START;
            g->met_mask |= (uint16_t)(1u << CONS_TIEUT);
            if (g->friendship[CONS_TIEUT] < 5) g->friendship[CONS_TIEUT]++;
            g->chapter = 2;
            game_set_banner(g, chapter_titles[2]);
            game_toast(g, "도끼 · 낚싯대 · 씨앗 3개를 받았다!");
            sfx_emit(g, SFX_CHAPTER);
            burst_particles(g, g->px, g->py - 12, 8, 16, RGB8(255, 230, 140), 0);
            g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
            dlg_script_advance(g);
            break;
        case DLG_LIME_TALK:
            if (idx == 0) {
                g->flags |= F_QF_ACTIVE;
                g->quest_flower = count_planted(g);
                if (g->quest_flower > BED_COUNT) g->quest_flower = BED_COUNT;
                game_toast(g, "라임의 부탁을 받았다! 화단에 꽃씨를 심어요.");
                sfx_emit(g, SFX_CHIME);
                g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
                dlg_script_advance(g);
                game_start_dialogue(g, CONS_RIEUL, 1, "화단은 광장 아래쪽에 있어! 씨앗을 심으면 돼!", DLG_VILLAGER_TALK, CONS_RIEUL);
            } else {
                dlg_script_advance(g);
            }
            break;
        case DLG_SONA_TALK:
            if (idx == 0) {
                g->flags |= F_QS_ACTIVE;
                g->quest_fish = g->fish > 2 ? 2 : g->fish;
                game_toast(g, "소나의 부탁을 받았다! 연못에서 물고기를 잡아요.");
                sfx_emit(g, SFX_CHIME);
                g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
                dlg_script_advance(g);
                game_start_dialogue(g, CONS_SIOT, 1, "연못 옆에 서서 A를 누르면 낚시가 시작돼!", DLG_VILLAGER_TALK, CONS_SIOT);
            } else {
                dlg_script_advance(g);
            }
            break;
        case DLG_DOTO_TALK:
            if (idx == 0) {
                g->flags |= F_QD_ACTIVE;
                g->quest_gather = count_gathered(g);
                if (g->quest_gather > 3) g->quest_gather = 3;
                game_toast(g, "도토리의 부탁을 받았다! 나뭇가지와 열매를 모아요.");
                sfx_emit(g, SFX_CHIME);
                g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
                dlg_script_advance(g);
                game_start_dialogue(g, CONS_DIGEUT, 1, "숲을 잘 찾아봐! 반짝이는 곳에 나뭇가지와 열매가 있어!", DLG_VILLAGER_TALK, CONS_DIGEUT);
            } else {
                dlg_script_advance(g);
            }
            break;
        case DLG_LIGHTHOUSE_TALK:
            if (idx == 0) {
                game_start_script(g, kLighthouseLit, SCRIPT_LEN(kLighthouseLit), DLG_LIGHTHOUSE_TALK, 1);
            }
            break;
        case DLG_OMOK_TALK:
            if (idx == 0) { g->quiz_idx = 0; g->quiz_correct = 0; quiz_show(g, 0); }
            break;
        case DLG_QUIZ_Q:
            if (idx == quiz_ans[arg]) {
                g->quiz_correct++;
                g->cheer = clampi(g->cheer + 8, 0, CHEER_MAX);
                sfx_emit(g, SFX_CHIME);
            } else {
                sfx_emit(g, SFX_ERROR);
            }
            g->quiz_idx = arg + 1;
            quiz_feedback(g, arg, idx == quiz_ans[arg]);
            break;
        case DLG_TRAVER_FEST:
            if (idx == 0) game_start_festival(g);
            break;
        default:
            break;
    }
}

static void story_dialogue_done(Game *g, int action, int arg)
{
    switch (action) {
        case DLG_ARRIVE_WELCOME:
            g->arrival_step = 3;
            g->arrival_fade = 1;
            break;
        case DLG_CH1_INTRO:
            game_start_script(g, kScriptCh1, SCRIPT_LEN(kScriptCh1), DLG_NONE, 0);
            break;
        case DLG_LIME_TALK:
            if (arg == 1) complete_quest_shard(g, F_QF_DONE, F_QF_ACTIVE, "별빛 조각 1개를 받았다! (1/3)", 1);
            break;
        case DLG_SONA_TALK:
            if (arg == 1) complete_quest_shard(g, F_QS_DONE, F_QS_ACTIVE, "별빛 조각 1개를 받았다! (2/3)", 1);
            break;
        case DLG_DOTO_TALK:
            if (arg == 1) complete_quest_shard(g, F_QD_DONE, F_QD_ACTIVE, "별빛 조각 1개를 받았다! (3/3)", 1);
            break;
        case DLG_KI_TALK:
            if (arg == 1) {
                g->flags &= ~F_HAS_PART;
                g->flags |= F_PART_GIVEN;
                game_toast(g, "파워 코어 전달 완료! 이제 420 등대 스위치를 올려요!");
                sfx_emit(g, SFX_CHIME);
                g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
            }
            break;
        case DLG_SHOP_TALK:
            if (arg == 1) {
                g->flags |= F_HAS_PART;
                game_toast(g, "파워 코어를 받았다! ㅋ 키보드에게 전하자.");
                sfx_emit(g, SFX_CHIME);
                g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
            }
            break;
        case DLG_LIGHTHOUSE_TALK:
            if (arg == 1) start_ch4(g);
            break;
        case DLG_QUIZ_CONT:
            if (arg >= 3) quiz_finish(g);
            else quiz_show(g, arg);
            break;
        case DLG_QUIZ_RESULT:
            if (arg == 1) {
                g->flags |= F_QUIZ_DONE;
                g->cheer = clampi(g->cheer + 12, 0, CHEER_MAX);
                game_toast(g, "수수께끼 통과! 마을 기운이 올라갔어요!");
                sfx_emit(g, SFX_CHIME);
                g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
            } else {
                g->quiz_idx = 0;
                g->quiz_correct = 0;
                game_toast(g, "한 번 더 도전해 보세요!");
            }
            break;
        case DLG_GREET_PAGE2:
            if (arg >= 0 && arg < CONS_COUNT)
                game_start_dialogue(g, arg, 0, kGreet2[arg], DLG_VILLAGER_TALK, arg);
            break;
        case DLG_FEST_PAGE2:
            if (arg >= 0 && arg < CONS_COUNT)
                game_start_dialogue(g, arg, 1, kFest2[arg], DLG_VILLAGER_TALK, arg);
            break;
        case DLG_VILLAGER_TALK:
            if (g->chapter == 5 && !g->finale_started && g->fest_mask == 0x3FFF)
                start_finale(g);
            break;
        case DLG_FINALE:
            game_start_credits(g);
            break;
        case DLG_TREE_TALK:
            if (g->chapter == 5 && !g->finale_started) start_finale(g);
            break;
        default:
            break;
    }
}

/* ====================================================================== */
/*  actions: context detection & execution                                 */
/* ====================================================================== */

typedef struct {
    int kind, arg, wx, wy, hy;
} ActionInfo;

static int dist2(int ax, int ay, int bx, int by)
{
    int dx = ax - bx, dy = ay - by;
    return dx * dx + dy * dy;
}

static ActionInfo compute_action(const Game *g)
{
    ActionInfo best;
    int bestd = 0x7FFFFFFF;
    int i;

    best.kind = ACT_NONE; best.arg = 0; best.wx = g->px; best.wy = g->py - 30; best.hy = 0;
    if (g->state != ST_PLAY || g->bot_mode != BOT_HUD || g->dlg.active) return best;

    /* NPCs */
    for (i = 0; i < CONS_COUNT; i++) {
        int wx, wy, hop;
        int d;
        npc_pos(g, i, &wx, &wy, &hop);
        d = dist2(g->px, g->py, wx, wy);
        if (d <= 24 * 24 && d < bestd) {
            best.kind = ACT_TALK; best.arg = i;
            best.wx = wx; best.wy = wy - 30; best.hy = 0; bestd = d;
        }
    }
    /* structures */
    for (i = 0; i < STR_COUNT_TOTAL; i++) {
        const StructureDef *d = &str_defs[i];
        int ax, ay, dd, kind = ACT_NONE, hy = 36;
        if (d->kind == STR_COTTAGE) continue;
        structure_anchor(i, &ax, &ay);
        dd = dist2(g->px, g->py, ax, ay);
        switch (d->kind) {
            case STR_HOUSE: kind = ACT_HOUSE_DOOR; hy = 34; break;
            case STR_SHOP: kind = ACT_SHOP_DOOR; hy = 34; break;
            case STR_SERVER: kind = ACT_SERVER_DOOR; hy = 32; break;
            case STR_LIGHTHOUSE: kind = ACT_LIGHTHOUSE; hy = 68; break;
            case STR_JOHAB: kind = ACT_JOHAB; hy = 58; break;
            default: break;
        }
        if (kind == ACT_NONE) continue;
        if (dd <= 22 * 22 && dd < bestd) {
            best.kind = kind; best.arg = i;
            best.wx = ax; best.wy = ay - hy; best.hy = 0; bestd = dd;
        }
    }
    /* flower beds */
    for (i = 0; i < BED_COUNT; i++) {
        int bx, by, dd;
        bed_center(i, &bx, &by);
        dd = dist2(g->px, g->py, bx, by);
        if (dd <= 21 * 21 && dd < bestd) {
            best.kind = ACT_FLOWER; best.arg = i;
            best.wx = bx; best.wy = by - 26; best.hy = 0; bestd = dd;
        }
    }
    /* gather spots */
    for (i = 0; i < GATHER_COUNT; i++) {
        int sx, sy, dd;
        if (g->gather_mask & (1 << i)) continue;
        spot_center(i, &sx, &sy);
        dd = dist2(g->px, g->py, sx, sy);
        if (dd <= 17 * 17 && dd < bestd) {
            best.kind = ACT_GATHER; best.arg = i;
            best.wx = sx; best.wy = sy - 22; best.hy = 0; bestd = dd;
        }
    }
    /* pond fishing: any 4-neighbour tile of the player is water */
    {
        int ptx = g->px >> 4, pty = g->py >> 4;
        static const int ddx[4] = { 1, -1, 0, 0 }, ddy[4] = { 0, 0, 1, -1 };
        int k;
        for (k = 0; k < 4; k++) {
            if (map_char(ptx + ddx[k], pty + ddy[k]) == '~') {
                int dd = 18 * 18 - 1;
                if (dd < bestd) {
                    best.kind = ACT_FISH; best.arg = 0;
                    best.wx = g->px; best.wy = g->py - 28; best.hy = 0; bestd = dd;
                }
                break;
            }
        }
    }
    return best;
}

int game_get_action(const Game *g, int *arg_out)
{
    ActionInfo a = compute_action(g);
    if (arg_out) *arg_out = a.arg;
    return a.kind;
}

/* ====================================================================== */
/*  fishing                                                                */
/* ====================================================================== */

static void fish_start(Game *g)
{
    g->bot_mode = BOT_FISH;
    g->fish_phase = 0;
    g->fish_timer = 0;
    g->fish_wait = 48 + (int)(rng_next(g) % 84);
    g->fish_bar = 0;
    g->fish_dir = 1;
    g->fish_zone = 30;
    g->fish_zone_w = 13;
    g->fish_kind = 0;
    g->fish_anim = 0;
    g->moving = 0;
    sfx_emit(g, SFX_CAST);
}

static void fish_close(Game *g)
{
    if (g->bot_mode == BOT_FISH) g->bot_mode = BOT_HUD;
    g->fish_phase = 0;
}

static void fish_miss(Game *g)
{
    g->fish_phase = 2;
    g->fish_timer = 0;
    g->fish_kind = -1;
    sfx_emit(g, SFX_SPLASH);
}

static void fish_success(Game *g)
{
    char buf[96];
    int roll = (int)(rng_next(g) % 100);
    int kind = roll < 6 ? 2 : (roll < 20 ? 1 : 0);
    g->fish_phase = 2;
    g->fish_timer = 0;
    g->fish_kind = kind;
    g->fish++;
    if (kind == 1) g->fish_m2++;
    if (kind == 2) g->fish_gold++;
    g->coins += (uint32_t)fish_reward[kind];
    if (g->coins > (uint32_t)COINS_MAX) g->coins = COINS_MAX;
    if ((g->flags & F_QS_ACTIVE) && !(g->flags & F_QS_DONE) && g->quest_fish < 2) g->quest_fish++;
    sfx_emit(g, SFX_CATCH);
    burst_particles(g, g->px, g->py - 16, 6, 14,
                    kind == 2 ? RGB8(255, 220, 80) : (kind == 1 ? RGB8(140, 230, 255) : RGB8(255, 255, 255)), 0);
    s_copy(buf, sizeof(buf), fish_name[kind]);
    s_cat(buf, sizeof(buf), "를 잡았다! +");
    s_cat_int(buf, sizeof(buf), fish_reward[kind]);
    s_cat(buf, sizeof(buf), "c");
    game_toast(g, buf);
    g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
}

static void fish_update(Game *g, const GameInput *in)
{
    int confirm = (in->keys_down & GK_A) != 0;
    int cancel = (in->keys_down & GK_B) != 0;
    int tap = in->touch_down;
    g->fish_anim++;
    if (in->keys_down & GK_SELECT) return; /* sound toggle handled globally */
    if (g->fish_phase == 0) {
        if (cancel || (tap && in->tx >= FISH_CANCEL_X && in->tx < FISH_CANCEL_X + FISH_CANCEL_W &&
                       in->ty >= FISH_CANCEL_Y && in->ty < FISH_CANCEL_Y + FISH_CANCEL_H)) {
            fish_close(g);
            return;
        }
        g->fish_timer++;
        if (g->fish_timer >= g->fish_wait) {
            g->fish_phase = 1;
            g->fish_timer = 0;
            g->fish_bar = 0;
            g->fish_dir = 1;
            g->fish_zone = 28 + (int)(rng_next(g) % 44);
            sfx_emit(g, SFX_BITE);
        }
    } else if (g->fish_phase == 1) {
        int press;
        g->fish_timer++;
        g->fish_bar += g->fish_dir * 2;
        if (g->fish_bar >= 100) { g->fish_bar = 100; g->fish_dir = -1; }
        else if (g->fish_bar <= 0) { g->fish_bar = 0; g->fish_dir = 1; }
        press = confirm || tap;
        if (press) {
            int diff = g->fish_bar - g->fish_zone;
            if (diff < 0) diff = -diff;
            if (diff <= g->fish_zone_w) fish_success(g);
            else fish_miss(g);
        } else if (g->fish_timer >= 110) {
            fish_miss(g);
        }
    } else if (g->fish_phase == 2) {
        g->fish_timer++;
        if (g->fish_timer >= 12 && (confirm || tap)) fish_close(g);
        else if (g->fish_timer >= 300) fish_close(g);
    }
}

/* ====================================================================== */
/*  house / bag / dex / credits                                            */
/* ====================================================================== */

static void house_slot_action(Game *g, int i)
{
    char buf[96];
    int cost;
    if (i < 0 || i >= FURN_COUNT) return;
    cost = furn_cost[i];
    if (!(g->furn_owned & (1 << i))) {
        if (g->coins >= (uint32_t)cost) {
            g->coins -= (uint32_t)cost;
            g->furn_owned |= (1 << i);
            g->furn_placed |= (1 << i);
            sfx_emit(g, SFX_BUY);
            s_copy(buf, sizeof(buf), furn_name[i]);
            s_cat(buf, sizeof(buf), " 구매 완료! 방이 아늑해졌어요.");
            game_toast(g, buf);
            g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
        } else {
            sfx_emit(g, SFX_ERROR);
            game_toast(g, "코인이 부족해요!");
        }
    } else {
        if (g->furn_placed & (1 << i)) {
            g->furn_placed &= ~(1 << i);
            s_copy(buf, sizeof(buf), furn_name[i]);
            s_cat(buf, sizeof(buf), "을(를) 가방에 넣었어요.");
        } else {
            g->furn_placed |= (1 << i);
            s_copy(buf, sizeof(buf), furn_name[i]);
            s_cat(buf, sizeof(buf), "을(를) 배치했어요!");
        }
        game_toast(g, buf);
        sfx_emit(g, SFX_CLICK);
        g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
    }
}

static void open_bag(Game *g)
{
    g->bot_mode = BOT_BAG;
    g->dlg.active = 0;
    sfx_emit(g, SFX_OPEN);
}

static void open_dex(Game *g)
{
    g->bot_mode = BOT_DEX;
    g->dex_sel = 0;
    g->dlg.active = 0;
    sfx_emit(g, SFX_OPEN);
}

static void update_house(Game *g, const GameInput *in)
{
    if (in->keys_down & GK_B) { g->bot_mode = BOT_HUD; sfx_emit(g, SFX_CLICK); return; }
    if (in->keys_down & GK_RIGHT) { if (g->house_sel % 2 == 0) g->house_sel++; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_LEFT)  { if (g->house_sel % 2 == 1) g->house_sel--; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_DOWN)  { if (g->house_sel < 2) g->house_sel += 2; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_UP)    { if (g->house_sel >= 2) g->house_sel -= 2; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_A) house_slot_action(g, g->house_sel);
    if (in->touch_down) {
        int i;
        if (in->tx >= HOUSE_CLOSE_X && in->tx < HOUSE_CLOSE_X + HOUSE_CLOSE_W &&
            in->ty >= HOUSE_CLOSE_Y && in->ty < HOUSE_CLOSE_Y + HOUSE_CLOSE_H) {
            g->bot_mode = BOT_HUD; sfx_emit(g, SFX_CLICK); return;
        }
        for (i = 0; i < FURN_COUNT; i++) {
            int rx, ry, rw, rh;
            furn_slot_rect(i, &rx, &ry, &rw, &rh);
            if (in->tx >= rx && in->tx < rx + rw && in->ty >= ry && in->ty < ry + rh) {
                g->house_sel = i;
                house_slot_action(g, i);
                return;
            }
        }
    }
}

static void update_dex(Game *g, const GameInput *in)
{
    if (in->keys_down & (GK_B | GK_Y)) { g->bot_mode = BOT_HUD; sfx_emit(g, SFX_CLICK); return; }
    if (in->keys_down & GK_RIGHT) { if (g->dex_sel % 2 == 0 && g->dex_sel < CONS_COUNT - 1) g->dex_sel++; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_LEFT)  { if (g->dex_sel % 2 == 1) g->dex_sel--; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_DOWN)  { if (g->dex_sel < CONS_COUNT - 2) g->dex_sel += 2; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_UP)    { if (g->dex_sel >= 2) g->dex_sel -= 2; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_A) { sfx_emit(g, SFX_TALK); }
    if (in->touch_down) {
        int i;
        if (in->tx >= DEX_CLOSE_X && in->tx < DEX_CLOSE_X + DEX_CLOSE_W &&
            in->ty >= DEX_CLOSE_Y && in->ty < DEX_CLOSE_Y + DEX_CLOSE_H) {
            g->bot_mode = BOT_HUD; sfx_emit(g, SFX_CLICK); return;
        }
        for (i = 0; i < CONS_COUNT; i++) {
            int rx, ry, rw, rh;
            dex_cell_rect(i, &rx, &ry, &rw, &rh);
            if (in->tx >= rx && in->tx < rx + rw && in->ty >= ry && in->ty < ry + rh) {
                g->dex_sel = i;
                sfx_emit(g, SFX_CLICK);
                return;
            }
        }
    }
}

static void update_bag(Game *g, const GameInput *in)
{
    if (in->keys_down & (GK_B | GK_X | GK_A)) { g->bot_mode = BOT_HUD; sfx_emit(g, SFX_CLICK); return; }
    if (in->touch_down) {
        /* close button area: top-right pill (reuses house close rect) */
        if (in->tx >= HOUSE_CLOSE_X && in->tx < HOUSE_CLOSE_X + HOUSE_CLOSE_W &&
            in->ty >= HOUSE_CLOSE_Y && in->ty < HOUSE_CLOSE_Y + HOUSE_CLOSE_H) {
            g->bot_mode = BOT_HUD; sfx_emit(g, SFX_CLICK);
        }
    }
}

static void update_credits(Game *g, const GameInput *in)
{
    g->credits_timer++;
    if (g->credits_timer >= CREDITS_LEN + 240) { game_finish_credits(g); return; }
    if (g->credits_timer > 24) {
        if ((in->keys_down & (GK_A | GK_START)) || in->touch_down) game_finish_credits(g);
    }
}

/* ====================================================================== */
/*  action execution                                                       */
/* ====================================================================== */

int game_action(Game *g)
{
    ActionInfo a;
    int arg = 0;
    if (g->state != ST_PLAY || g->bot_mode != BOT_HUD || g->dlg.active) return ACT_NONE;
    a = compute_action(g);
    arg = a.arg;
    switch (a.kind) {
        case ACT_TALK:
            sfx_emit(g, SFX_CLICK);
            game_talk_to(g, arg);
            break;
        case ACT_GATHER: {
            char buf[96];
            int kind = spot_tiles[arg][0];
            if (g->gather_mask & (1 << arg)) break;
            g->gather_mask |= (1 << arg);
            if (kind == 0) { if (g->wood < CAP_ITEMS) g->wood++; g->coins += 2; }
            else { if (g->berry < CAP_ITEMS) g->berry++; g->coins += 3; }
            if (g->coins > (uint32_t)COINS_MAX) g->coins = COINS_MAX;
            if ((g->flags & F_QD_ACTIVE) && !(g->flags & F_QD_DONE) && g->quest_gather < 3) g->quest_gather++;
            sfx_emit(g, SFX_GATHER);
            burst_particles(g, a.wx, a.wy + 20, 5, 12, kind == 0 ? RGB8(214, 170, 110) : RGB8(255, 120, 150), 0);
            s_copy(buf, sizeof(buf), kind == 0 ? "나뭇가지 +1" : "열매 +1");
            if ((g->flags & F_QD_ACTIVE) && !(g->flags & F_QD_DONE)) {
                s_cat(buf, sizeof(buf), " · 모으기 ");
                s_cat_int(buf, sizeof(buf), g->quest_gather);
                s_cat(buf, sizeof(buf), "/3");
            }
            game_toast(g, buf);
            g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
            break;
        }
        case ACT_FLOWER: {
            char buf[96];
            int i = arg;
            if (i < 0 || i >= BED_COUNT) break;
            if (g->flower_state[i] == 0) {
                if (g->seeds <= 0) { sfx_emit(g, SFX_ERROR); game_toast(g, "씨앗이 없어요!"); break; }
                g->seeds--;
                g->flower_state[i] = 1;
                g->flower_timer[i] = 0;
                if ((g->flags & F_QF_ACTIVE) && !(g->flags & F_QF_DONE) && g->quest_flower < BED_COUNT) g->quest_flower++;
                sfx_emit(g, SFX_PLANT);
                burst_particles(g, a.wx, a.wy + 12, 5, 10, RGB8(150, 240, 140), 0);
                s_copy(buf, sizeof(buf), "꽃씨를 심었다!");
                if ((g->flags & F_QF_ACTIVE) && !(g->flags & F_QF_DONE)) {
                    s_cat(buf, sizeof(buf), " (");
                    s_cat_int(buf, sizeof(buf), g->quest_flower);
                    s_cat(buf, sizeof(buf), "/3 송이)");
                }
                game_toast(g, buf);
                g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
            } else {
                sfx_emit(g, SFX_CLICK);
                game_toast(g, g->flower_state[i] == 2 ? "꽃이 활짝 피었어요!" : "꽃이 자라고 있어요!");
            }
            break;
        }
        case ACT_FISH:
            if (!(g->flags & F_HAS_ROD)) { sfx_emit(g, SFX_ERROR); game_toast(g, "낚싯대가 없어요!"); break; }
            fish_start(g);
            break;
        case ACT_HOUSE_DOOR:
            g->bot_mode = BOT_HOUSE;
            g->house_sel = 0;
            sfx_emit(g, SFX_OPEN);
            break;
        case ACT_SHOP_DOOR:
            sfx_emit(g, SFX_CLICK);
            game_talk_to(g, CONS_NIEUN);
            break;
        case ACT_SERVER_DOOR:
            sfx_emit(g, SFX_CLICK);
            game_talk_to(g, CONS_KIEUK);
            break;
        case ACT_LIGHTHOUSE:
            if (g->chapter == 3 && (g->flags & F_PART_GIVEN) && !(g->flags & F_LIGHT_LIT)) {
                game_start_dialogue(g, CONS_TIEUT, 1, "스위치를 올려서 420 등대를 밝힐까요?", DLG_LIGHTHOUSE_TALK, 0);
                dlg_add_choice(g, "올린다!");
                dlg_add_choice(g, "잠깐만!");
            } else if (g->flags & F_LIGHT_LIT) {
                game_start_dialogue(g, -1, 0, "420 등대가 환하게 빛나고 있어요! 별빛이 마을을 감싸요.", DLG_VILLAGER_TALK, CONS_TIEUT);
            } else {
                game_start_dialogue(g, -1, 0, "420 등대는 아직 꺼져 있어요. ㅋ 키보드가 방법을 알 거예요.", DLG_VILLAGER_TALK, CONS_TIEUT);
            }
            break;
        case ACT_JOHAB:
            if (g->chapter == 1) {
                game_start_dialogue(g, -1, 0, "조합의 나무가 조용히 흔들려요. 별빛이 사라진 것 같아요...", DLG_VILLAGER_TALK, CONS_TIEUT);
            } else if (g->chapter == 2) {
                char buf[128];
                s_copy(buf, sizeof(buf), "나무 이파리가 살랑살랑! 별빛 조각 ");
                s_cat_int(buf, sizeof(buf), g->shards);
                s_cat(buf, sizeof(buf), "/3을 모아 오세요.");
                game_start_dialogue(g, -1, 0, buf, DLG_VILLAGER_TALK, CONS_TIEUT);
            } else if (g->chapter == 3) {
                game_start_dialogue(g, -1, 0, "조합의 나무가 420 등대를 걱정하는 것 같아요.", DLG_VILLAGER_TALK, CONS_TIEUT);
            } else if (g->chapter == 4) {
                game_start_dialogue(g, -1, 0, "나무가 살랑살랑! 축제가 곧 시작될 것 같아요!", DLG_VILLAGER_TALK, CONS_TIEUT);
            } else if (g->chapter == 5) {
                if (g->festival_frames >= FESTIVAL_MIN && !g->finale_started) {
                    game_start_dialogue(g, -1, 1, "조합의 나무가 환하게 빛나요! 별빛 축제의 피날레를 시작해요!", DLG_TREE_TALK, 0);
                } else {
                    game_start_dialogue(g, -1, 0, "나무가 별빛을 모으고 있어요...", DLG_VILLAGER_TALK, CONS_TIEUT);
                }
            } else {
                game_start_dialogue(g, -1, 1, "조합의 나무가 오늘도 반짝반짝! 와 줘서 고마워요!", DLG_VILLAGER_TALK, CONS_TIEUT);
            }
            break;
        default:
            break;
    }
    return a.kind;
}

/* ====================================================================== */
/*  lifecycle                                                              */
/* ====================================================================== */

void game_init(Game *g)
{
    if (!g) return;
    memset(g, 0, sizeof(*g));
    g->state = ST_TITLE;
    g->bot_mode = BOT_HUD;
    g->chapter = 1;
    g->coins = START_COINS;
    g->rng = 0x4200C0DEu;
    g->day_time = 600;
    g->flags = F_SOUND;
    g->player_color = PC_MINT;
    s_copy(g->player_name, sizeof(g->player_name), "친구");
    s_copy(g->town_name, sizeof(g->town_name), "피클의 숲");
    g->px = SPAWN_X;
    g->py = SPAWN_Y;
    g->cam_x_q8 = g->px << 8;
    g->title_sel = 0;
}

void game_set_save_available(Game *g, int ok)
{
    if (g) g->save_available = ok ? 1 : 0;
}

void game_save_done(Game *g, int ok, int manual)
{
    if (!g) return;
    g->save_request = 0;
    if (ok) {
        g->save_dirty = 0;
        if (manual) {
            g->save_manual = 0;
            game_toast(g, "저장 완료! (pickle_forest.sav)");
            sfx_emit(g, SFX_SAVE);
        }
    } else {
        if (manual) {
            g->save_manual = 0;
            game_toast(g, "SD 없음 · RAM 모드로 계속");
        }
    }
}

void game_new_game(Game *g)
{
    uint32_t rng = g->rng;
    int sound = (g->flags & F_SOUND) ? 1 : 0;
    PetLink pet = g->pet;
    int save_available = g->save_available;
    game_init(g);
    g->rng = rng ? rng : 0x4200C0DEu;
    g->pet = pet;
    g->save_available = save_available;
    g->flags = sound ? F_SOUND : 0;
    g->state = ST_ARRIVAL;
    g->arrival_step = 0;
    g->arrival_frames = 0;
    g->arrival_fade = 0;
    g->bot_mode = BOT_DIALOGUE;
    g->day_time = 3400;    /* sunset bus ride */
    g->title_sel = 0;
    arrival_ask_name(g);
}

int game_continue(Game *g)
{
    if (!g || !g->save_loaded) return 0;
    g->state = ST_PLAY;
    g->bot_mode = BOT_HUD;
    g->dlg.active = 0;
    g->dlg.script = 0;
    g->arrival_fade = 0;
    g->arrival_step = 3;
    g->cam_x_q8 = g->px << 8;
    g->camera_snap = 1;
    g->pdir = 0;
    g->moving = 0;
    g->wave_frames = 0;
    g->festival_frames = 0;
    g->fest_mask = 0;
    g->finale_started = 0;
    g->credits_timer = 0;
    g->part_n = 0;
    if (g->chapter == 5) g->day_time = DAY_NIGHT;
    game_toast(g, "다시 오신 걸 환영해요!");
    sfx_emit(g, SFX_CHIME);
    return 1;
}

static void enter_world(Game *g)
{
    g->state = ST_PLAY;
    g->bot_mode = BOT_HUD;
    g->arrival_fade = 0;
    g->dlg.active = 0;
    g->dlg.script = 0;
    g->day_time = 540;      /* morning */
    g->px = SPAWN_X;
    g->py = SPAWN_Y;
    g->cam_x_q8 = g->px << 8;
    g->camera_snap = 1;
    g->pdir = 0;
    g->moving = 0;
    g->chapter = 1;
    g->wave_frames = 300;
    game_set_banner(g, chapter_titles[1]);
    game_toast(g, "피클의 숲에 도착했어요!");
    sfx_emit(g, SFX_CHAPTER);
    g->save_request = 1; g->save_dirty = 1; g->save_manual = 0;
}

/* ====================================================================== */
/*  update: title / arrival / play                                         */
/* ====================================================================== */

static int in_rect(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void title_activate(Game *g, int sel)
{
    if (sel == 0) {
        game_new_game(g);
    } else if (sel == 1) {
        if (g->save_loaded) game_continue(g);
        else sfx_emit(g, SFX_ERROR);
    } else {
        g->flags ^= F_SOUND;
        if (g->flags & F_SOUND) sfx_emit(g, SFX_CLICK);
    }
}

static void update_title(Game *g, const GameInput *in)
{
    uint16_t all = (uint16_t)(GK_L | GK_R | GK_X | GK_Y);
    if ((in->keys_held & all) == all) {
        if (!g->gold_combo_latch) {
            g->gold_combo_latch = 1;
            if (!(g->flags & F_GOLD_UNLOCKED)) g->flags |= F_GOLD_UNLOCKED | F_GOLD_GLOW;
            else g->flags ^= F_GOLD_GLOW;
            sfx_emit(g, SFX_GOLD);
        }
    } else {
        g->gold_combo_latch = 0;
    }
    if (in->keys_down & GK_UP) { g->title_sel = (g->title_sel + 2) % 3; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_DOWN) { g->title_sel = (g->title_sel + 1) % 3; sfx_emit(g, SFX_CLICK); }
    if (in->keys_down & GK_A) title_activate(g, g->title_sel);
    if (in->touch_down) {
        int i;
        for (i = 0; i < 3; i++) {
            int rx, ry, rw, rh;
            title_btn_rect(i, &rx, &ry, &rw, &rh);
            if (in_rect(in->tx, in->ty, rx, ry, rw, rh)) {
                g->title_sel = i;
                title_activate(g, i);
                break;
            }
        }
    }
}

static void update_arrival(Game *g, const GameInput *in)
{
    g->arrival_frames++;
    if (g->arrival_fade > 0) {
        g->arrival_fade++;
        if (g->arrival_fade >= 36) enter_world(g);
        return;
    }
    if (g->bot_mode == BOT_PICKER) { picker_update(g, in); return; }
    dialogue_update(g, in);
}

static void player_move(Game *g, const GameInput *in)
{
    int dx = ((in->keys_held & GK_RIGHT) ? 1 : 0) - ((in->keys_held & GK_LEFT) ? 1 : 0);
    int dy = ((in->keys_held & GK_DOWN) ? 1 : 0) - ((in->keys_held & GK_UP) ? 1 : 0);
    int sp = PLAYER_SPEED_Q8;
    int steps;
    if (dx != 0 && dy != 0) sp = (sp * 3) / 4;
    g->moving = (dx != 0 || dy != 0);
    if (dx > 0) g->pdir = 3;
    else if (dx < 0) g->pdir = 2;
    else if (dy > 0) g->pdir = 0;
    else if (dy < 0) g->pdir = 1;

    if (dx != 0) {
        int dir = dx;
        g->stepx_acc += sp;
        steps = g->stepx_acc >> 8;
        g->stepx_acc &= 255;
        while (steps > 0) {
            int nx = g->px + dir;
            if (nx - PLAYER_R >= 0 && nx + PLAYER_R < WORLD_PX_W &&
                map_walkable(g, (nx - PLAYER_R) >> 4, g->py >> 4) &&
                map_walkable(g, (nx + PLAYER_R) >> 4, g->py >> 4) &&
                map_walkable(g, nx >> 4, (g->py + 3) >> 4) &&
                map_walkable(g, nx >> 4, (g->py - 3) >> 4)) {
                g->px = nx;
            } else { g->stepx_acc = 0; break; }
            steps--;
        }
    } else g->stepx_acc = 0;
    if (dy != 0) {
        int dir = dy;
        g->stepy_acc += sp;
        steps = g->stepy_acc >> 8;
        g->stepy_acc &= 255;
        while (steps > 0) {
            int ny = g->py + dir;
            if (ny - PLAYER_R >= 0 && ny + PLAYER_R < WORLD_PX_H &&
                map_walkable(g, (g->px - PLAYER_R) >> 4, ny >> 4) &&
                map_walkable(g, (g->px + PLAYER_R) >> 4, ny >> 4) &&
                map_walkable(g, g->px >> 4, (ny + 3) >> 4) &&
                map_walkable(g, g->px >> 4, (ny - 3) >> 4)) {
                g->py = ny;
            } else { g->stepy_acc = 0; break; }
            steps--;
        }
    } else g->stepy_acc = 0;

    if (g->moving) {
        g->pwalk_timer++;
        if (g->pwalk_timer >= 10) {
            g->pwalk_timer = 0; g->pwalk ^= 1; sfx_emit(g, SFX_STEP);
            /* tiny footstep dust puffs behind the player */
            game_add_particle(g, g->px - 2 + (int)(rng_next(g) % 5), g->py - 1, 0, -1, 10, RGB8(232, 226, 208), 3);
            game_add_particle(g, g->px - 4 + (int)(rng_next(g) % 9), g->py, 0, -1, 8, RGB8(224, 218, 198), 3);
        }
    } else {
        g->pwalk_timer = 0;
        g->pwalk = 0;
    }
}

static void story_check(Game *g)
{
    /* chapter 2 -> 3 when all three shards are collected */
    if (g->chapter == 2 && (g->flags & F_QUESTS_DONE) == F_QUESTS_DONE) {
        start_ch3(g);
        return;
    }
    /* golden 420 glow: walking near the 420 lighthouse after it is lit */
    if (g->chapter >= 4 && (g->flags & F_LIGHT_LIT) && !(g->flags & F_GOLD_GLOW)) {
        if (dist2(g->px, g->py, 192, 60) <= 46 * 46) trigger_gold_glow(g);
    }
    /* festival progression */
    if (g->chapter == 5 && !g->finale_started) {
        if (g->festival_frames >= FESTIVAL_FRAMES) start_finale(g);
    }
}

static void update_play(Game *g, const GameInput *in)
{
    if (g->toast_frames > 0) g->toast_frames--;
    if (g->chapter_banner_frames > 0) g->chapter_banner_frames--;
    if (g->gold_glow_frames > 0) g->gold_glow_frames--;
    if (g->wave_frames > 0) g->wave_frames--;

    /* day/night clock */
    g->day_time++;
    if (g->day_time >= DAY_CYCLE) g->day_time = 0;

    /* flower growth */
    {
        int i;
        for (i = 0; i < BED_COUNT; i++) {
            if (g->flower_state[i] == 1) {
                g->flower_timer[i]++;
                if (g->flower_timer[i] >= 150) {
                    g->flower_state[i] = 2;
                    {
                        int bx, by;
                        bed_center(i, &bx, &by);
                        burst_particles(g, bx, by - 6, 5, 10, RGB8(255, 170, 210), 0);
                    }
                }
            }
        }
    }

    /* festival timers & fireworks */
    if (g->chapter == 5 && !g->finale_started) g->festival_frames++;
    if ((g->chapter == 5 || g->bot_mode == BOT_CREDITS) && (g->frames % 24) == 0) {
        int fx = 130 + (int)(rng_next(g) % 120);
        int fy = 128 + (int)(rng_next(g) % 56);
        static const int cols[3] = { 0 };
        (void)cols;
        burst_particles(g, fx, fy, 8, 22, RGB8(255, 214, 90), 1);
        sfx_emit(g, SFX_FIREWORK);
    }
    if ((g->flags & F_GOLD_GLOW) && (g->frames % 6) == 0) {
        int gx = 192 + (int)(rng_next(g) % 48) - 24;
        int gy = 34 + (int)(rng_next(g) % 34) - 8;
        game_add_particle(g, gx, gy, (int)(rng_next(g) % 3) - 1, -1, 26, RGB8(255, 224, 90), 2);
    }

    update_particles(g);

    switch (g->bot_mode) {
        case BOT_HUD:
            if (g->dlg.active) { dialogue_update(g, in); break; }
            player_move(g, in);
            if (in->keys_down & GK_A) game_action(g);
            if (in->keys_down & GK_X) open_bag(g);
            if (in->keys_down & GK_Y) open_dex(g);
            if (in->touch_down) {
                int i;
                for (i = 0; i < 4; i++) {
                    int rx, ry, rw, rh;
                    hud_btn_rect(i, &rx, &ry, &rw, &rh);
                    if (in_rect(in->tx, in->ty, rx, ry, rw, rh)) {
                        if (i == 0) open_bag(g);
                        else if (i == 1) open_dex(g);
                        else if (i == 2) game_action(g);
                        else {
                            g->save_manual = 1;
                            g->save_request = 1;
                            g->save_dirty = 1;
                        }
                        break;
                    }
                }
            }
            break;
        case BOT_DIALOGUE:
            dialogue_update(g, in);
            break;
        case BOT_FISH:
            fish_update(g, in);
            break;
        case BOT_DEX:
            update_dex(g, in);
            break;
        case BOT_BAG:
            update_bag(g, in);
            break;
        case BOT_HOUSE:
            update_house(g, in);
            break;
        case BOT_CREDITS:
            update_credits(g, in);
            break;
        case BOT_PICKER:
            picker_update(g, in);
            break;
        default:
            break;
    }

    if (g->state == ST_PLAY && g->bot_mode == BOT_HUD && !g->dlg.active) {
        story_check(g);
    }
    if (g->state == ST_PLAY && g->bot_mode == BOT_HUD && !g->dlg.active) {
        ActionInfo a = compute_action(g);
        g->act_kind = a.kind;
        g->act_arg = a.arg;
        g->act_wx = a.wx;
        g->act_wy = a.wy;
        g->act_hy = a.hy;
        /* camera follows the player horizontally */
        {
            int target = g->px << 8;
            if (g->camera_snap) { g->cam_x_q8 = target; g->camera_snap = 0; }
            else g->cam_x_q8 += (target - g->cam_x_q8) >> 2;
        }
    } else {
        g->act_kind = ACT_NONE;
    }
}

void game_update(Game *g, const GameInput *in)
{
    if (!g || !in) return;
    g->sfx_n = 0;
    g->frames++;
    if (in->keys_down & GK_SELECT) {
        g->flags ^= F_SOUND;
        if (g->flags & F_SOUND) sfx_emit(g, SFX_CLICK);
    }
    if (g->state == ST_TITLE) update_title(g, in);
    else if (g->state == ST_ARRIVAL) update_arrival(g, in);
    else update_play(g, in);
}

int day_phase(int day_time)
{
    if (day_time < 0) day_time = 0;
    day_time %= DAY_CYCLE;
    if (day_time < DAY_SUNSET) return TIME_DAY;
    if (day_time < DAY_NIGHT) return TIME_SUNSET;
    return TIME_NIGHT;
}

const char *time_name(int phase)
{
    if (phase == TIME_SUNSET) return "노을";
    if (phase == TIME_NIGHT) return "밤";
    return "낮";
}

/* ====================================================================== */
/*  story audit (headless verification of every script line)               */
/* ====================================================================== */

static int audit_text(const char *t, int max_lines, int nchoice_max)
{
    char lines[4][72];
    int n;
    if (!t) return 1;
    n = game_text_wrap(t, 232, lines, 4);
    if (n > max_lines) return 1;
    {
        const char *p = t;
        while (*p) {
            int cp = cp_decode(&p);
            if (!gfx_glyph_exists((uint32_t)cp)) return 1;
        }
    }
    (void)nchoice_max;
    return 0;
}

static int audit_script(const ScriptPage *pages, int n)
{
    int i, bad = 0;
    for (i = 0; i < n; i++) {
        if (audit_text(pages[i].text, 4, 3)) bad++;
        if (pages[i].nchoice > 3) bad++;
        {
            int k;
            for (k = 0; k < pages[i].nchoice && k < 3; k++)
                if (!pages[i].choice[k] || gfx_text_width(pages[i].choice[k], 1) > DLG_BTN_W - 12) bad++;
        }
    }
    return bad;
}

/* returns the number of problems found across all story tables (0 = clean) */
int game_story_audit(void)
{
    int bad = 0, i;
    bad += audit_script(kScriptCh1, SCRIPT_LEN(kScriptCh1));
    bad += audit_script(kLimeIntro, SCRIPT_LEN(kLimeIntro));
    bad += audit_script(kLimeDone, SCRIPT_LEN(kLimeDone));
    bad += audit_script(kSonaIntro, SCRIPT_LEN(kSonaIntro));
    bad += audit_script(kSonaDone, SCRIPT_LEN(kSonaDone));
    bad += audit_script(kDotoIntro, SCRIPT_LEN(kDotoIntro));
    bad += audit_script(kDotoDone, SCRIPT_LEN(kDotoDone));
    bad += audit_script(kScriptCh3, SCRIPT_LEN(kScriptCh3));
    bad += audit_script(kKiIntro, SCRIPT_LEN(kKiIntro));
    bad += audit_script(kShopPart, SCRIPT_LEN(kShopPart));
    bad += audit_script(kKiDeliver, SCRIPT_LEN(kKiDeliver));
    bad += audit_script(kLighthouseLit, SCRIPT_LEN(kLighthouseLit));
    bad += audit_script(kOmokIntro, SCRIPT_LEN(kOmokIntro));
    bad += audit_script(kQuizPass, SCRIPT_LEN(kQuizPass));
    bad += audit_script(kQuizFail, SCRIPT_LEN(kQuizFail));
    bad += audit_script(kFestOpen, SCRIPT_LEN(kFestOpen));
    bad += audit_script(kFinale, SCRIPT_LEN(kFinale));
    for (i = 0; i < CONS_COUNT; i++) {
        int ch;
        for (ch = 1; ch <= 6; ch++)
            if (kChat[i][ch] && audit_text(kChat[i][ch], 4, 0)) bad++;
        if (audit_text(cons_fav[i], 2, 0)) bad++;
        if (audit_text(cons_greet[i], 2, 0)) bad++;
        if (audit_text(kGreet2[i], 4, 0)) bad++;
        if (audit_text(kFest1[i], 4, 0)) bad++;
        if (audit_text(kFest2[i], 4, 0)) bad++;
        if (gfx_text_width(cons_name[i], 1) > 100) bad++;
        if (gfx_text_width(cons_role[i], 1) > 110) bad++;
    }
    for (i = 0; i < 3; i++) {
        if (audit_text(quiz_q[i], 4, 3)) bad++;
        if (gfx_text_width(quiz_opt[i][0], 1) > DLG_BTN_W - 12 ||
            gfx_text_width(quiz_opt[i][1], 1) > DLG_BTN_W - 12 ||
            gfx_text_width(quiz_opt[i][2], 1) > DLG_BTN_W - 12) bad++;
    }
    for (i = 0; i < FURN_COUNT; i++) {
        if (gfx_text_width(furn_name[i], 1) > 96) bad++;
        if (gfx_text_width(furn_desc[i], 1) > 96) bad++;
    }
    for (i = 0; i < 3; i++) if (gfx_text_width(fish_name[i], 1) > 200) bad++;
    for (i = 0; i < PC_COUNT; i++) if (gfx_text_width(player_color_name[i], 1) > DLG_BTN_W - 12) bad++;
    return bad;
}
