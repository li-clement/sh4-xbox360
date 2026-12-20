#include "cheats.h"
#include "../runtime/rt.h"
#ifdef __XBOX360__
#include <xsdk/kernel.h>
#endif

/* SH4 GOG PC 静态重编译内存地址（已由 src/recomp/gen 反编译验证）：
 *   0x010A0F28 (float): Henry 当前血量（初始 100.0f，sub_0052CC60 / sub_0052D0B0 / sub_0052D1D0）
 *   0x010A0F4C (float): Henry 血量上限（通常 100.0f，sub_0052D1D0）
 *   0x013D7B60 (10 * 8 字节): Henry 身上 10 格背包（sub_004F5830 / sub_004F5A70 / sub_004F5A80）
 *     +4 (uint16_t): 数量 / 枪械当前装弹数
 *     +6 (uint8_t):  物品 ID（0x01=手枪子弹, 0x02=左轮子弹, 0x10=手枪, 0x11=理查德左轮）
 */
#define SH4_HP_CUR_VA      0x010A0F28u
#define SH4_HP_MAX_VA      0x010A0F4Cu
#define SH4_INV_BASE_VA    0x013D7B60u
#define SH4_INV_SLOTS      10u
#define SH4_INV_STRIDE     8u

#define ITEM_PISTOL_AMMO   0x01u
#define ITEM_REVOLVER_AMMO 0x02u
#define ITEM_PISTOL        0x10u
#define ITEM_REVOLVER      0x11u

static int g_cheat_open = 0;
static int g_cheat_cursor = 0;       /* 0=Infinite Health, 1=Max Weapon Ammo, 2=Close */
static int g_inf_health = 0;
static int g_max_ammo = 0;
static int g_game_menu_frame = -100;
static int g_eat_frames = 0;         /* 关闭菜单后短暂吞掉残留按键，防止误触游戏原菜单 */
static uint16_t g_prev_buttons = 0;
static int g_prev_stick_y = 0;

void cheat_notify_game_menu_frame(void) {
    g_game_menu_frame = rt_frame;
}

int cheat_is_in_game_menu(void) {
    return (rt_frame - g_game_menu_frame) <= 2;
}

int cheat_is_open(void) { return g_cheat_open; }
int cheat_get_inf_health(void) { return g_inf_health; }
int cheat_get_max_ammo(void) { return g_max_ammo; }
int cheat_get_cursor(void) { return g_cheat_cursor; }

void cheat_get_live_stats(float *hp_cur, float *hp_max, int *pistol_ammo, int *revolver_ammo) {
    float cur = MEMF(SH4_HP_CUR_VA);
    float mx  = MEMF(SH4_HP_MAX_VA);
    if (!(mx >= 1.0f && mx <= 10000.0f)) { cur = 0.0f; mx = 0.0f; }
    if (hp_cur) *hp_cur = cur;
    if (hp_max) *hp_max = mx;

    int pa = -1, ra = -1;
    for (uint32_t i = 0; i < SH4_INV_SLOTS; i++) {
        uint8_t id = MEM8(SH4_INV_BASE_VA + i * SH4_INV_STRIDE + 6u);
        uint16_t cnt = MEM16(SH4_INV_BASE_VA + i * SH4_INV_STRIDE + 4u);
        if (id == ITEM_PISTOL) pa = (int)cnt;
        else if (id == ITEM_REVOLVER) ra = (int)cnt;
    }
    if (pistol_ammo) *pistol_ammo = pa;
    if (revolver_ammo) *revolver_ammo = ra;
}

void cheat_tick_memory(void) {
    if (g_inf_health) {
        float mx = MEMF(SH4_HP_MAX_VA);
        float cur = MEMF(SH4_HP_CUR_VA);
        if (mx >= 1.0f && mx <= 10000.0f && cur > 0.0f && cur < mx) {
            MEMF_W(SH4_HP_CUR_VA, mx);
        }
    }
    if (g_max_ammo) {
        for (uint32_t i = 0; i < SH4_INV_SLOTS; i++) {
            uint32_t slot = SH4_INV_BASE_VA + i * SH4_INV_STRIDE;
            uint8_t id = MEM8(slot + 6u);
            if (id == ITEM_PISTOL) {
                uint16_t cur = MEM16(slot + 4u);
                if (cur < 10u) MEM16_W(slot + 4u, 10u);
            } else if (id == ITEM_REVOLVER) {
                uint16_t cur = MEM16(slot + 4u);
                if (cur < 6u) MEM16_W(slot + 4u, 6u);
            } else if (id == ITEM_PISTOL_AMMO || id == ITEM_REVOLVER_AMMO) {
                uint16_t cur = MEM16(slot + 4u);
                if (cur > 0u && cur < 99u) MEM16_W(slot + 4u, 99u);
            }
        }
    }
}

int cheat_handle_x360_pad(uint16_t buttons, int16_t lx, int16_t ly) {
#ifdef __XBOX360__
    (void)lx;
    uint16_t pressed = (uint16_t)(buttons & ~g_prev_buttons);
    int stick_y = (ly > 16000) ? -1 : ((ly < -16000) ? 1 : 0);
    int stick_up   = (stick_y == -1 && g_prev_stick_y != -1);
    int stick_down = (stick_y ==  1 && g_prev_stick_y !=  1);

    int lb_rb_now  = ((buttons & INPUT_GAMEPAD_LEFT_SHOULDER) && (buttons & INPUT_GAMEPAD_RIGHT_SHOULDER));
    int lb_rb_prev = ((g_prev_buttons & INPUT_GAMEPAD_LEFT_SHOULDER) && (g_prev_buttons & INPUT_GAMEPAD_RIGHT_SHOULDER));
    int lb_rb_trig = lb_rb_now && !lb_rb_prev;

    g_prev_buttons = buttons;
    g_prev_stick_y = stick_y;

    if (!g_cheat_open) {
        int open_from_menu = cheat_is_in_game_menu() && ((pressed & INPUT_GAMEPAD_Y) != 0);
        if (open_from_menu || lb_rb_trig) {
            g_cheat_open = 1;
            g_cheat_cursor = 0;
            rt_log("CHEATS: menu opened (hp=%d ammo=%d)", g_inf_health, g_max_ammo);
            return 1;
        }
        if (g_eat_frames > 0) {
            g_eat_frames--;
            return 1;
        }
        return 0;
    }

    /* 作弊菜单打开状态：方向键/左摇杆选择，A/左右切换，B/Start/Back/LB+RB 关闭 */
    if ((pressed & INPUT_GAMEPAD_DPAD_UP) || stick_up) {
        g_cheat_cursor = (g_cheat_cursor + 2) % 3;
    } else if ((pressed & INPUT_GAMEPAD_DPAD_DOWN) || stick_down) {
        g_cheat_cursor = (g_cheat_cursor + 1) % 3;
    } else if (pressed & (INPUT_GAMEPAD_A | INPUT_GAMEPAD_DPAD_LEFT | INPUT_GAMEPAD_DPAD_RIGHT)) {
        if (g_cheat_cursor == 0) {
            g_inf_health = !g_inf_health;
            rt_log("CHEATS: Infinite Health -> %s", g_inf_health ? "ON" : "OFF");
        } else if (g_cheat_cursor == 1) {
            g_max_ammo = !g_max_ammo;
            rt_log("CHEATS: Max Weapon Ammo -> %s", g_max_ammo ? "ON" : "OFF");
        } else if (pressed & INPUT_GAMEPAD_A) {
            g_cheat_open = 0;
            g_eat_frames = 10;
            rt_log("CHEATS: menu closed");
        }
    } else if ((pressed & (INPUT_GAMEPAD_B | INPUT_GAMEPAD_START | INPUT_GAMEPAD_BACK | INPUT_GAMEPAD_Y)) || lb_rb_trig) {
        g_cheat_open = 0;
        g_eat_frames = 10;
        rt_log("CHEATS: menu closed");
    }
    return 1;
#else
    (void)buttons; (void)lx; (void)ly;
    return 0;
#endif
}
