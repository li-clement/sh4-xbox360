#pragma once
#include <stdint.h>

/* 通知作弊菜单：当前帧正在绘制游戏内暂停/选项菜单 */
void cheat_notify_game_menu_frame(void);

/* 每帧执行：根据开关维持血量不减与武器子弹最大 */
void cheat_tick_memory(void);

/* 处理 Xbox 360 手柄输入；返回 1 表示输入已被作弊菜单接管（不应透传给游戏） */
int cheat_handle_x360_pad(uint16_t buttons, int16_t lx, int16_t ly);

/* 菜单与开关状态查询 */
int cheat_is_open(void);
int cheat_is_in_game_menu(void);
int cheat_get_inf_health(void);
int cheat_get_max_ammo(void);
int cheat_get_cursor(void);

/* 读取当前角色实时血量与枪械装弹量（用于菜单状态显示） */
void cheat_get_live_stats(float *hp_cur, float *hp_max, int *pistol_ammo, int *revolver_ammo);
