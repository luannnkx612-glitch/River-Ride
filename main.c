/*
 * River Raid - Sega Mega Drive / Genesis (SGDK 2.x)
 * Direct reimplementation of the game logic: vertical river scroller,
 * jet, ships, helicopters, fuel depots, destructible bridges.
 *
 * World model
 *   dist  = total pixels scrolled. World pixel line W is shown on screen
 *           line y = 223 - (W - dist). World row w = W / 8 lives in plane
 *           tile row (27 - w) & 31, so the 32-row BG_B plane is a ring buffer.
 */
#include <genesis.h>
#include "resources.h"

#define PLAYER_Y     176
#define MAX_ENT      8
#define MAX_BRIDGE   3
#define MAX_BOOM     4
#define BRIDGE_GAP   96
#define FUEL_MAX     255
#define START_LIVES  3

/* tile indexes inside bg_tiles */
enum { T_WATER, T_WAVE, T_GRASS, T_GRASS2, T_BANK_L, T_BANK_R, T_BR_HI, T_BR_LO };
enum { ST_TITLE, ST_PLAY, ST_DEAD, ST_OVER };
enum { E_NONE, E_SHIP, E_HELI, E_FUEL };

typedef struct { u8 type; s16 x; s16 vx; s32 wy; u8 w, h; Sprite *spr; } Ent;
typedef struct { u8 on, alive; u32 w0; } Bridge;
typedef struct { u8 t; s16 x, y; Sprite *spr; } Boom;

/* ---- world ---- */
static u8  bL[32], bR[32];          /* water columns [bL, bR) per world row */
static s8  dirL, dirR;
static u8  curL, curR;
static u32 dist, lastK;
static u32 nextBridge, lastBridgeW, nextEnemyRow, nextFuelRow;
static u8  bridgeStage, spawnOn;
static u16 bgBase;

/* ---- objects ---- */
static Ent    ents[MAX_ENT];
static Bridge bridges[MAX_BRIDGE];
static Boom   booms[MAX_BOOM];
static Sprite *sprPlayer, *sprBullet;
static u8  bulletOn;
static s16 bulletX, bulletY;

/* ---- game state ---- */
static u8  state, paused, curSpeed, invuln;
static s16 px;
static u16 deadTimer, fuel, fuelTick, frame, prevPad;
static u32 score;
static u8  lives, level;
static u32 shownScore = 0xFFFFFFFF;

static u16 rnd(u16 n) { return random() % n; }

static u8 overlap(s16 ax, s16 ay, s16 aw, s16 ah, s16 bx, s16 by, s16 bw, s16 bh)
{
    return (ax < bx + bw) && (ax + aw > bx) && (ay < by + bh) && (ay + ah > by);
}

static s16 screenY(s32 wy, u8 h) { return (s16)(224 - h - (wy - (s32)dist)); }

/* ------------------------------------------------------------------ */
/* effects                                                             */
/* ------------------------------------------------------------------ */
static void addBoom(s16 x, s16 y)
{
    for (u8 i = 0; i < MAX_BOOM; i++) {
        if (booms[i].spr) continue;
        booms[i].spr = SPR_addSprite(&spr_boom, x, y, TILE_ATTR(PAL1, FALSE, FALSE, FALSE));
        if (!booms[i].spr) return;
        SPR_setVisibility(booms[i].spr, AUTO_FAST);
        booms[i].t = 24;
        booms[i].x = x;
        booms[i].y = y;
        return;
    }
}

static void updateBooms(void)
{
    for (u8 i = 0; i < MAX_BOOM; i++) {
        if (!booms[i].spr) continue;
        booms[i].y += curSpeed;
        if (--booms[i].t == 0) {
            SPR_releaseSprite(booms[i].spr);
            booms[i].spr = NULL;
        } else {
            SPR_setPosition(booms[i].spr, booms[i].x, booms[i].y);
        }
    }
}

/* ------------------------------------------------------------------ */
/* river generation                                                    */
/* ------------------------------------------------------------------ */
static void drawRow(u32 w, u8 mode)   /* mode 0 river, 1 bridge low row, 2 bridge high row */
{
    u8 i = w & 31;
    u16 pr = (27u - w) & 31u;
    s16 l = bL[i], r = bR[i];

    for (s16 c = 0; c < 40; c++) {
        u16 t;
        if (mode && c >= l - 2 && c <= r + 2) t = (mode == 1) ? T_BR_LO : T_BR_HI;
        else if (c < l - 1)  t = ((((u32)c * 7) + w * 5) % 5 == 0) ? T_GRASS2 : T_GRASS;
        else if (c == l - 1) t = T_BANK_L;
        else if (c < r)      t = ((((u32)c * 13) + w * 7) % 11 == 0) ? T_WAVE : T_WATER;
        else if (c == r)     t = T_BANK_R;
        else                 t = ((((u32)c * 3) + w * 11) % 5 == 0) ? T_GRASS2 : T_GRASS;
        VDP_setTileMapXY(BG_B, TILE_ATTR_FULL(PAL1, FALSE, FALSE, FALSE, bgBase + t), c, pr);
    }
}

static void killEnt(Ent *e)
{
    if (e->spr) SPR_releaseSprite(e->spr);
    e->spr = NULL;
    e->type = E_NONE;
}

static void spawnEnt(u8 type, u32 w)
{
    Ent *e = NULL;
    for (u8 i = 0; i < MAX_ENT; i++) if (ents[i].type == E_NONE) { e = &ents[i]; break; }
    if (!e) return;

    const SpriteDefinition *def;
    switch (type) {
        case E_SHIP: def = &spr_ship; e->w = 24; e->h = 8;  break;
        case E_HELI: def = &spr_heli; e->w = 16; e->h = 16; break;
        default:     def = &spr_fuel; e->w = 16; e->h = 24; break;
    }
    s16 minx = bL[w & 31] * 8 + 6;
    s16 maxx = bR[w & 31] * 8 - e->w - 6;
    if (maxx <= minx) return;

    e->spr = SPR_addSprite(def, 0, -64, TILE_ATTR(PAL1, FALSE, FALSE, FALSE));
    if (!e->spr) return;
    SPR_setVisibility(e->spr, AUTO_FAST);
    e->type = type;
    e->x  = minx + rnd(maxx - minx);
    e->wy = (s32)w * 8;
    e->vx = 0;
    if (type != E_FUEL) {
        s16 sp = 1 + (level >= 3);
        e->vx = rnd(2) ? sp : -sp;
    }
}

static void evolveBounds(u32 w)
{
    if (rnd(5) == 0) dirL = (s8)rnd(3) - 1;
    if (rnd(5) == 0) dirR = (s8)rnd(3) - 1;
    if (w & 1) { /* banks move at most 1 column per 2 rows: always dodgeable */
        curL += dirL;
        curR += dirR;
    }
    if (curL < 2)  { curL = 2;  dirL = 1;  }
    if (curL > 14) { curL = 14; dirL = -1; }
    if (curR > 38) { curR = 38; dirR = -1; }
    if (curR < 26) { curR = 26; dirR = 1;  }
}

static void makeRow(u32 w)
{
    u8 i = w & 31;

    if (bridgeStage == 1) {               /* upper half of a bridge */
        bL[i] = bL[(w - 1) & 31];
        bR[i] = bR[(w - 1) & 31];
        drawRow(w, 2);
        bridgeStage = 0;
        return;
    }

    evolveBounds(w);
    bL[i] = curL;
    bR[i] = curR;

    if (spawnOn && w >= nextBridge) {
        for (u8 b = 0; b < MAX_BRIDGE; b++) {
            if (!bridges[b].on) {
                bridges[b].on = 1; bridges[b].alive = 1; bridges[b].w0 = w;
                break;
            }
        }
        bridgeStage = 1;
        lastBridgeW = w;
        nextBridge = w + BRIDGE_GAP;
        drawRow(w, 1);
        return;
    }

    drawRow(w, 0);

    if (spawnOn && w >= 45 && (nextBridge - w) > 6 && (w - lastBridgeW) > 6) {
        if (w >= nextFuelRow) {
            spawnEnt(E_FUEL, w);
            nextFuelRow = w + 30 + rnd(25);
        } else if (w >= nextEnemyRow) {
            spawnEnt(rnd(2) ? E_SHIP : E_HELI, w);
            nextEnemyRow = w + 3 + rnd(8 - (level > 4 ? 4 : level));
        }
    }
}

static void scroll(u8 speed)
{
    dist += speed;
    while (lastK < (dist >> 3)) {
        lastK++;
        makeRow(lastK + 31);
    }
    VDP_setVerticalScroll(BG_B, (256 - (dist & 255)) & 255);
}

static void resetWorld(void)
{
    for (u8 i = 0; i < MAX_ENT; i++) killEnt(&ents[i]);
    for (u8 i = 0; i < MAX_BRIDGE; i++) bridges[i].on = 0;
    dist = 0; lastK = 0;
    curL = 8; curR = 32; dirL = dirR = 0;
    bridgeStage = 0;
    nextBridge = 100; lastBridgeW = 0;
    nextEnemyRow = 50; nextFuelRow = 60;
    for (u32 w = 0; w < 32; w++) makeRow(w);
    VDP_setVerticalScroll(BG_B, 0);
}

/* ------------------------------------------------------------------ */
/* HUD                                                                 */
/* ------------------------------------------------------------------ */
static void drawHud(void)
{
    char buf[12];
    if (shownScore != score) {
        shownScore = score;
        VDP_drawText("SCORE", 1, 0);
        uintToStr(score, buf, 6);
        VDP_drawText(buf, 7, 0);
    }
    VDP_drawText("LIVES", 30, 0);
    uintToStr(lives, buf, 1);
    VDP_drawText(buf, 36, 0);

    char bar[20] = "FUEL [..........]";
    u16 n = (fuel * 10) / (FUEL_MAX + 1);
    for (u16 i = 0; i < n; i++) bar[6 + i] = '#';
    VDP_drawText(bar, 1, 27);
}

/* ------------------------------------------------------------------ */
/* player                                                              */
/* ------------------------------------------------------------------ */
static void killPlayer(void)
{
    if (state != ST_PLAY) return;
    addBoom(px, PLAYER_Y);
    SPR_setVisibility(sprPlayer, HIDDEN);
    bulletOn = 0;
    SPR_setVisibility(sprBullet, HIDDEN);
    if (lives) lives--;
    state = ST_DEAD;
    deadTimer = 90;
    curSpeed = 0;
}

static void respawn(void)
{
    for (u8 i = 0; i < MAX_ENT; i++) killEnt(&ents[i]);
    u32 w = (dist + 223 - (PLAYER_Y + 8)) >> 3;
    px = ((bL[w & 31] + bR[w & 31]) * 4) - 8;
    fuel = FUEL_MAX;
    invuln = 150;
    state = ST_PLAY;
    SPR_setVisibility(sprPlayer, VISIBLE);
}

static void destroyBridge(Bridge *b, s16 x, s16 y)
{
    b->alive = 0;
    drawRow(b->w0, 0);
    drawRow(b->w0 + 1, 0);
    addBoom(x - 24, y);
    addBoom(x, y);
    addBoom(x + 24, y);
    score += 500;
}

static void playLogic(void)
{
    u16 pad = JOY_readJoypad(JOY_1);
    u16 pressed = pad & ~prevPad;
    prevPad = pad;

    if (pressed & BUTTON_START) {
        paused ^= 1;
        if (paused) VDP_drawText("PAUSE", 17, 13);
        else        VDP_clearTextArea(17, 13, 5, 1);
    }
    if (paused) return;

    /* movement */
    if (pad & BUTTON_LEFT)  px -= 2;
    if (pad & BUTTON_RIGHT) px += 2;
    if (px < 0) px = 0;
    if (px > 304) px = 304;
    curSpeed = 2;
    if (pad & BUTTON_UP)   curSpeed = 3;
    if (pad & BUTTON_DOWN) curSpeed = 1;

    if ((pressed & (BUTTON_A | BUTTON_B | BUTTON_C)) && !bulletOn) {
        bulletOn = 1;
        bulletX = px + 4;
        bulletY = PLAYER_Y - 6;
        SPR_setVisibility(sprBullet, VISIBLE);
    }

    scroll(curSpeed);

    /* fuel */
    if (++fuelTick >= 10) {
        fuelTick = 0;
        if (fuel) fuel--;
    }
    if (fuel == 0) { killPlayer(); return; }

    /* banks */
    u32 wA = (dist + 223 - PLAYER_Y) >> 3;
    u32 wB = (dist + 223 - (PLAYER_Y + 15)) >> 3;
    s16 maxL = 0, minR = 320;
    for (u32 w = wB; w <= wA; w++) {
        s16 l = bL[w & 31] * 8, r = bR[w & 31] * 8;
        if (l > maxL) maxL = l;
        if (r < minR) minR = r;
    }
    if (px + 3 < maxL || px + 13 > minR) {
        if (invuln) {
            if (px + 3 < maxL)  px = maxL - 3;
            if (px + 13 > minR) px = minR - 13;
        } else { killPlayer(); return; }
    }

    /* bullet */
    if (bulletOn) {
        bulletY -= 6;
        if (bulletY < -8) { bulletOn = 0; SPR_setVisibility(sprBullet, HIDDEN); }
        else SPR_setPosition(sprBullet, bulletX, bulletY);
    }

    /* bridges */
    for (u8 b = 0; b < MAX_BRIDGE; b++) {
        Bridge *br = &bridges[b];
        if (!br->on) continue;
        s16 sy = screenY((s32)br->w0 * 8, 16);
        if (sy >= 224) {                  /* passed */
            if (br->alive == 0 || invuln) level++;
            br->on = 0;
            continue;
        }
        if (!br->alive) continue;
        if (bulletOn && overlap(bulletX + 2, bulletY, 4, 8, 0, sy, 320, 16)) {
            destroyBridge(br, bulletX, sy);
            bulletOn = 0;
            SPR_setVisibility(sprBullet, HIDDEN);
        } else if (!invuln && overlap(px + 2, PLAYER_Y + 2, 12, 12, 0, sy, 320, 16)) {
            killPlayer();
            return;
        }
    }

    /* entities */
    for (u8 i = 0; i < MAX_ENT; i++) {
        Ent *e = &ents[i];
        if (e->type == E_NONE) continue;
        s16 sy = screenY(e->wy, e->h);
        if (sy >= 224) { killEnt(e); continue; }

        if (e->vx) {
            u8 r = (e->wy >> 3) & 31;
            s16 lx = bL[r] * 8 + 2;
            s16 rx = bR[r] * 8 - e->w - 2;
            e->x += e->vx;
            if (e->x < lx) { e->x = lx; e->vx = (e->vx < 0) ? -e->vx : e->vx; }
            if (e->x > rx) { e->x = rx; e->vx = (e->vx > 0) ? -e->vx : e->vx; }
        }
        SPR_setPosition(e->spr, e->x, sy);
        if (e->type == E_HELI) SPR_setFrame(e->spr, (frame >> 2) & 1);

        if (bulletOn && overlap(bulletX + 2, bulletY, 4, 8, e->x, sy, e->w, e->h)) {
            addBoom(e->x + e->w / 2 - 8, sy + e->h / 2 - 8);
            score += (e->type == E_SHIP) ? 30 : (e->type == E_HELI) ? 60 : 80;
            killEnt(e);
            bulletOn = 0;
            SPR_setVisibility(sprBullet, HIDDEN);
            continue;
        }
        if (overlap(px + 2, PLAYER_Y + 2, 12, 12, e->x, sy, e->w, e->h)) {
            if (e->type == E_FUEL) {
                fuel += 4;
                if (fuel > FUEL_MAX) fuel = FUEL_MAX;
            } else if (!invuln) {
                killPlayer();
                return;
            }
        }
    }

    if (invuln) {
        invuln--;
        SPR_setVisibility(sprPlayer, (invuln & 4) ? HIDDEN : VISIBLE);
    }
    SPR_setPosition(sprPlayer, px, PLAYER_Y);
}

/* ------------------------------------------------------------------ */
/* game flow                                                           */
/* ------------------------------------------------------------------ */
static void showTitle(void)
{
    VDP_clearPlane(BG_A, TRUE);
    spawnOn = 0;
    resetWorld();
    curSpeed = 1;
    SPR_setVisibility(sprPlayer, HIDDEN);
    SPR_setVisibility(sprBullet, HIDDEN);
    VDP_drawText("R I V E R   R A I D", 10, 8);
    VDP_drawText("MEGA DRIVE EDITION", 11, 10);
    VDP_drawText("PRESS START", 14, 16);
    VDP_drawText("A/B/C FIRE   UP/DOWN SPEED", 7, 20);
    state = ST_TITLE;
}

static void startGame(void)
{
    VDP_clearPlane(BG_A, TRUE);
    setRandomSeed(frame ^ 0x5A5A);
    spawnOn = 1;
    score = 0; lives = START_LIVES; level = 0;
    shownScore = 0xFFFFFFFF;
    paused = 0; bulletOn = 0; fuelTick = 0;
    resetWorld();
    state = ST_DEAD;      /* respawn() flips it to ST_PLAY */
    respawn();
    invuln = 60;
}

int main(bool hardReset)
{
    if (!hardReset) SYS_hardReset();

    SPR_init();
    PAL_setPalette(PAL1, spr_player.palette->data, DMA);
    bgBase = TILE_USER_INDEX;
    VDP_loadTileSet(&bg_tiles, bgBase, DMA);

    sprPlayer = SPR_addSprite(&spr_player, 152, PLAYER_Y, TILE_ATTR(PAL1, FALSE, FALSE, FALSE));
    sprBullet = SPR_addSprite(&spr_bullet, 0, -16, TILE_ATTR(PAL1, FALSE, FALSE, FALSE));
    for (u8 i = 0; i < MAX_ENT; i++) { ents[i].type = E_NONE; ents[i].spr = NULL; }
    for (u8 i = 0; i < MAX_BOOM; i++) booms[i].spr = NULL;

    showTitle();

    while (TRUE) {
        frame++;
        u16 pad;

        switch (state) {
        case ST_TITLE:
            scroll(curSpeed);
            pad = JOY_readJoypad(JOY_1);
            if ((pad & BUTTON_START) && !(prevPad & BUTTON_START)) { prevPad = pad; startGame(); }
            prevPad = pad;
            break;

        case ST_PLAY:
            playLogic();
            drawHud();
            break;

        case ST_DEAD:
            updateBooms();
            if (deadTimer && --deadTimer == 0) {
                if (lives == 0) {
                    state = ST_OVER;
                    VDP_drawText("GAME OVER", 15, 13);
                    VDP_drawText("PRESS START", 14, 15);
                } else respawn();
            }
            drawHud();
            break;

        case ST_OVER:
            updateBooms();
            pad = JOY_readJoypad(JOY_1);
            if ((pad & BUTTON_START) && !(prevPad & BUTTON_START)) { prevPad = pad; showTitle(); }
            else prevPad = pad;
            break;
        }

        if (state == ST_PLAY) updateBooms();

        SPR_update();
        SYS_doVBlankProcess();
    }
    return 0;
}
