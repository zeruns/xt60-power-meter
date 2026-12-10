/**
 * @file sim_scenes.c
 * @brief 场景脚本：构建界面 → 模拟真实触摸交互 → 截图（设置页全状态覆盖）
 *
 * 交互一律走**触摸路径**（而不是直接调用内部函数），因此场景本身就是
 * 一份"可执行的验收流程"：哪个按钮点不中、哪页打开后布局崩了，
 * 都会直接体现在截图（及控制台"未找到文本"告警）里。
 *
 * 点击目标用**文本语义查找**（find_text），避免硬编码坐标：
 * 先在屏幕与顶层图层里按文本找 label，再向上找可点击祖先、
 * 滚动到可见后取中心点点击 —— 与真人手指操作等价且更稳。
 *
 * 回归判定：控制台不得出现 `[scene] !!` 告警（tools/ci/run_ci.ps1 会检查），
 * 出现即说明某个按钮/文本在当前布局下点不到或未按预期响应。
 */
#include "sim.h"

#include <stdio.h>
#include <string.h>

#include "lvgl.h"

#include "button.h"
#include "lvgl_port.h"
#include "screens/splash.h"
#include "screen_measure.h"
#include "screen_settings.h" /* v0.6.3：场景直接调用 screen_settings_refresh() 复现 5Hz 刷新一拍 */
#include "screen_wave.h"
#include "settings.h"        /* v0.6.3：用 settings_set_* 模拟"网页控制台下发" */
#include "ui.h"
#include "ui_nav.h"

/* ============================================================
 * 场景辅助
 * ============================================================ */

static void shot(const char *name)
{
    sim_step(60);
    sim_shot(name);
}

/** @brief 对象是否落在当前屏幕可见范围内（过滤掉 tileview 中其他页的对象） */
static bool on_screen(lv_obj_t *o)
{
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    int w = 0;
    int h = 0;
    sim_get_resolution(&w, &h);
    if (a.x2 < 0 || a.y2 < 0 || a.x1 >= w || a.y1 >= h) {
        return false;
    }
    return true;
}

/** @brief 深度优先查找文本匹配的 label（跳过隐藏对象——如已关闭的对话框） */
static lv_obj_t *find_text_rec(lv_obj_t *root, const char *text)
{
    if (root == NULL || lv_obj_is_hidden(root)) {
        /* 关键：msgbox 关闭走 close_async（先 HIDDEN 再延迟删除），
         * 不过滤隐藏对象会点到"看不见的旧对话框按钮"上。 */
        return NULL;
    }
    if (lv_obj_check_type(root, &lv_label_class)) {
        const char *t = lv_label_get_text(root);
        if (t != NULL && strcmp(t, text) == 0 && on_screen(root)) {
            return root;
        }
    }
    uint32_t n = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *r = find_text_rec(lv_obj_get_child(root, i), text);
        if (r != NULL) {
            return r;
        }
    }
    return NULL;
}

/** @brief 在屏幕与顶层图层中查找文本（后者用于 msgbox） */
static lv_obj_t *find_text(const char *text)
{
    lv_obj_t *r = find_text_rec(lv_screen_active(), text);
    if (r == NULL) {
        r = find_text_rec(lv_layer_top(), text);
    }
    return r;
}

static lv_obj_t *clickable_ancestor(lv_obj_t *o)
{
    while (o != NULL && !lv_obj_is_clickable(o)) {
        o = lv_obj_get_parent(o);
    }
    return o;
}

static int tileview_scroll_x(void); /* 前向声明（定义在翻页辅助区） */

static void click_obj(lv_obj_t *o)
{
    int sx0 = tileview_scroll_x();
    lv_obj_scroll_to_view(o, LV_ANIM_OFF);
    sim_step(40);
    int sx1 = tileview_scroll_x();
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    printf("[scene] 点击 @(%d,%d)-(%d,%d) scroll_x %d->%d\n", (int)a.x1, (int)a.y1, (int)a.x2,
           (int)a.y2, sx0, sx1);
    sim_click((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2);
}

/**
 * @brief 把所有"有垂直滚动余量"的容器都滚到底
 *
 * 【为什么不只滚一个】深度优先只取第一个可滚容器时，当屏幕里同时存在多个
 * （tileview 的页 + 二级页浮层的内容区），可能选到不含目标控件的那个，导致
 * "目标明明存在却点不到"。遍历全部并逐个滚到底，可覆盖任意一处溢出
 * （如"显示设置"页被挤出首屏的角度按钮）。
 */
static void scroll_all_to_bottom(lv_obj_t *root)
{
    if (root == NULL || lv_obj_is_hidden(root)) {
        return;
    }
    if ((lv_obj_get_scroll_dir(root) & LV_DIR_VER) && lv_obj_get_scroll_bottom(root) > 4) {
        lv_obj_scroll_to_y(root, 10000, LV_ANIM_OFF);
    }
    uint32_t n = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < n; i++) {
        scroll_all_to_bottom(lv_obj_get_child(root, i));
    }
}

/** @brief 按文本点击（返回是否命中，未命中会打印告警——即"验收失败"）
 *
 * 找不到时先做一次"滚动回退"：把当前页中所有垂直有滚动余量的容器滚到底，
 * 以覆盖"核心按钮被挤出首屏、需要滚动才能点"的页面（如校准编辑页、
 * 显示设置页的角度按钮）。
 */
static bool click_text(const char *text)
{
    lv_obj_t *o = find_text(text);
    if (o == NULL) {
        /* 滚动回退：把所有可纵向滚动的容器都滚到底（含二级页浮层里的内容区），
         * 再找一次——覆盖"核心按钮被挤出首屏"的页面 */
        scroll_all_to_bottom(lv_screen_active());
        sim_step(60);
        o = find_text(text);
    }
    if (o == NULL) {
        printf("[scene] !! 未找到可点击文本: %s\n", text);
        return false;
    }
    lv_obj_t *c = clickable_ancestor(o);
    if (c == NULL) {
        printf("[scene] !! 文本无可点击祖先: %s\n", text);
        return false;
    }
    click_obj(c);
    return true;
}

/** @brief 查找第一个可见滑条（跳过隐藏对象） */
static lv_obj_t *find_slider_rec(lv_obj_t *root)
{
    if (root == NULL || lv_obj_is_hidden(root)) {
        return NULL;
    }
    if (lv_obj_check_type(root, &lv_slider_class) && on_screen(root)) {
        return root;
    }
    uint32_t n = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *r = find_slider_rec(lv_obj_get_child(root, i));
        if (r != NULL) {
            return r;
        }
    }
    return NULL;
}

/** @brief 把第一个滑条拖到指定百分比（0~100，控件量程内线性映射） */
static void drag_slider_to_percent(int percent)
{
    lv_obj_t *s = find_slider_rec(lv_screen_active());
    if (s == NULL) {
        printf("[scene] !! 未找到滑条\n");
        return;
    }
    lv_obj_scroll_to_view(s, LV_ANIM_OFF);
    sim_step(40);
    lv_area_t a;
    lv_obj_get_coords(s, &a);
    int y = (a.y1 + a.y2) / 2;
    int x_left = a.x1 + 12;
    int x_right = a.x2 - 12;
    int target = x_left + (x_right - x_left) * percent / 100;

    sim_touch_down(x_left, y);
    sim_step(40);
    for (int i = 1; i <= 6; i++) {
        sim_touch_move(x_left + (target - x_left) * i / 6, y);
        sim_step(25);
    }
    sim_touch_up();
    sim_step(150);
}

static void close_subpage_if_open(void); /* 前向声明（定义在翻页辅助区） */

/** @brief 按住某个文本按钮截"按下态"，随后松开
 *
 * 注：LVGL 9 在"按下→移出→松开"时仍可能派发 CLICKED（不校验释放位置），
 * 因此松开后若真的打开了二级页，立即用 close_subpage_if_open() 兜底关闭。
 */
static void press_text_snapshot(const char *text, const char *shot_name)
{
    lv_obj_t *o = find_text(text);
    if (o == NULL) {
        printf("[scene] !! 未找到文本: %s\n", text);
        return;
    }
    lv_obj_t *c = clickable_ancestor(o);
    lv_area_t a;
    lv_obj_get_coords(c, &a);
    int cx = (a.x1 + a.x2) / 2;
    int cy = (a.y1 + a.y2) / 2;

    sim_touch_down(cx, cy);
    sim_step(80);
    sim_shot(shot_name);
    sim_touch_up();
    sim_step(200);
    /* 若松开触发了点击（打开了页面），把它关掉，恢复首页状态 */
    close_subpage_if_open();
}

/* ============================================================
 * 翻页（触摸滑动为主，按键兜底）
 *
 * 诊断背景：波形页上从 chart 区域起手拖动时不翻页（疑与图表区域
 * 的拖动吞噬有关，待真机复核）。因此：
 *   · 滑动统一从顶部标题区起手（避开 chart）；
 *   · 每次翻页打印 tileview 的 scroll_x，滑动未到位则用 K2/K1 单击兜底，
 *     保证整组场景可完整执行（并留下"滑动失效"的明确证据）。
 * ============================================================ */

static lv_obj_t *find_tileview_rec(lv_obj_t *root)
{
    if (root == NULL) {
        return NULL;
    }
    if (lv_obj_check_type(root, &lv_tileview_class)) {
        return root;
    }
    uint32_t n = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *r = find_tileview_rec(lv_obj_get_child(root, i));
        if (r != NULL) {
            return r;
        }
    }
    return NULL;
}

static int tileview_scroll_x(void)
{
    lv_obj_t *tv = find_tileview_rec(lv_screen_active());
    return (tv != NULL) ? (int)lv_obj_get_scroll_x(tv) : -1;
}

/** @brief 左滑一页（从顶部起手），打印前后 scroll_x */
static void swipe_next_page(void)
{
    int w = 0;
    sim_get_resolution(&w, NULL);
    int x0 = tileview_scroll_x();
    sim_swipe(w - 24, 32, 24, 32, 6);
    sim_step(400);
    printf("[scene] 滑动翻页: scroll_x %d -> %d\n", x0, tileview_scroll_x());
}

/** @brief 右滑一页（回上一页），打印前后 scroll_x */
static void swipe_prev_page(void)
{
    int w = 0;
    sim_get_resolution(&w, NULL);
    int x0 = tileview_scroll_x();
    sim_swipe(24, 32, w - 24, 32, 6);
    sim_step(400);
    printf("[scene] 滑动翻页(回): scroll_x %d -> %d\n", x0, tileview_scroll_x());
}

/** @brief 确保停留在指定页（0=测量 / 1=波形 / 2=设置）：滑动优先，按键兜底
 *
 * 容差取页宽 1/4：旋转恢复后 tileview 的 scroll 位置不会自动重算
 * （如横→竖→横 后会停在 480 而非 568），此时会被判定为"页内错位"，
 * 通过一次页内滑动触发 snap 吸附回正位。
 */
static void ensure_page(int page_idx)
{
    int w = 0;
    sim_get_resolution(&w, NULL);
    int target = page_idx * w;
    int tol = w / 4;

    for (int guard = 0; guard < 5; guard++) {
        int x = tileview_scroll_x();
        if (x > target - tol && x < target + tol) {
            return;
        }
        if (x < target) {
            swipe_next_page();
            if (tileview_scroll_x() < target - tol) {
                /* 滑动未到位 → K2 单击（下一页）兜底 */
                ui_nav_handle_key(BUTTON_ID_USER, BUTTON_EVENT_SINGLE_CLICK);
                sim_step(320);
                printf("[scene] 按键兜底(→): scroll_x=%d\n", tileview_scroll_x());
            }
        } else {
            swipe_prev_page();
            if (tileview_scroll_x() > target + tol) {
                /* 滑动未到位 → K1 单击（上一页）兜底 */
                ui_nav_handle_key(BUTTON_ID_BOOT, BUTTON_EVENT_SINGLE_CLICK);
                sim_step(320);
                printf("[scene] 按键兜底(←): scroll_x=%d\n", tileview_scroll_x());
            }
        }
    }
    printf("[scene] !! ensure_page(%d) 未到位: scroll_x=%d\n", page_idx, tileview_scroll_x());
}

/** @brief 命中诊断：打印 (x,y) 处的对象链与顶层图层状态（排查"点不到"用） */
static void debug_hit_at(int x, int y)
{
    lv_point_t p = { (lv_coord_t)x, (lv_coord_t)y };
    printf("[scene] --- 命中诊断 (%d,%d) ---\n", x, y);

    lv_obj_t *top = lv_layer_top();
    printf("[scene] layer_top: clickable=%d children=%d\n", (int)lv_obj_is_clickable(top),
           (int)lv_obj_get_child_count(top));

    lv_obj_t *roots[2] = { top, lv_screen_active() };
    const char *names[2] = { "layer_top", "screen" };
    for (int r = 0; r < 2; r++) {
        lv_obj_t *o = roots[r];
        if (o == NULL) {
            continue;
        }
        printf("[scene] %s 链: ", names[r]);
        while (o != NULL) {
            lv_obj_t *next = NULL;
            uint32_t n = lv_obj_get_child_count(o);
            for (int32_t i = (int32_t)n - 1; i >= 0; i--) {
                lv_obj_t *ch = lv_obj_get_child(o, i);
                if (lv_obj_is_hidden(ch)) {
                    continue;
                }
                if (lv_obj_hit_test(ch, &p)) {
                    next = ch;
                    break;
                }
            }
            o = next;
            if (o == NULL) {
                break;
            }
            lv_area_t a;
            lv_obj_get_coords(o, &a);
            const char *cls = "obj";
            if (lv_obj_check_type(o, &lv_label_class)) {
                cls = "label";
            } else if (lv_obj_check_type(o, &lv_button_class)) {
                cls = "button";
            } else if (lv_obj_check_type(o, &lv_slider_class)) {
                cls = "slider";
            }
            printf("%s(%d,%d)-(%d,%d)c%d -> ", cls, (int)a.x1, (int)a.y1, (int)a.x2,
                   (int)a.y2, (int)lv_obj_is_clickable(o));
        }
        printf("END\n");
    }
}

/** @brief 关闭当前打开的二级页（若存在"< 返回"则点击它；幂等） */
static void close_subpage_if_open(void)
{
    for (int i = 0; i < 3; i++) {
        lv_obj_t *o = find_text("< 返回");
        if (o == NULL) {
            return; /* 已无二级页 */
        }
        lv_obj_t *btn = clickable_ancestor(o);
        if (btn == NULL) {
            printf("[scene] !! 返回按钮无可点击祖先\n");
            return;
        }
        click_obj(btn);
        sim_step(200);
    }
    printf("[scene] !! 二级页未能关闭\n");
    debug_hit_at(37, 38); /* 返回按钮中心：打印实际命中链 */
}

/** @brief 打开二级页：先确保回到首页（关闭残留浮层），再点击入口 */
static void open_sub_page(const char *entry_text)
{
    close_subpage_if_open();
    click_text(entry_text);
    sim_step(250);
}

/* ============================================================
 * v0.6.0 新增场景用的 mock 可控接口（实现在 mocks/mock_wifi_manager.c）
 * 通过它们把"WiFi 状态/模式/RSSI/扫描列表"调成想走查的形态。
 * ============================================================ */
#include "wifi_manager.h"

extern void mock_wifi_set_state(wifi_manager_state_t st);
extern void mock_wifi_set_mode(wifi_manager_mode_t m);
extern void mock_wifi_set_rssi(int8_t rssi);
extern void mock_wifi_set_scan_list(uint16_t n);
extern void mock_wifi_scan_finish(void);

/**
 * @brief 由"显示设置"页切换屏幕角度（0/90/180/270）
 *
 * 点角度按钮后 lvgl_port 改分辨率 → ui_nav 下一帧按新分辨率重建三页
 * （二级页随旧页关闭），step 450ms 足以跑完重建；随后翻到 page_after
 * （0=测量 / 1=波形 / 2=设置），ensure_page 按当前页宽校正滚动位置。
 */
static void rotate_to_angle(int deg, int page_after)
{
    char label[8];
    snprintf(label, sizeof(label), "%d°", deg);
    ensure_page(2);
    open_sub_page("显示设置");
    click_text(label);
    sim_step(450);
    ensure_page(page_after);
}

/* ============================================================
 * 场景序列
 * ============================================================ */

void sim_run_scenes(void)
{
    printf("=== XT60 模拟器场景开始 ===\n");

    /* 【v0.6.3】先初始化配置服务（真机在启动表第 5 步做）。
     * mock_settings 的 s_ready 为 false 时所有 get/set 都返回
     * ESP_ERR_INVALID_STATE，UI 就会走"取不到设置"的兜底默认值——那样
     * "外部下发 → 子页同步"这类场景根本跑不到真实分支，会得出假结论。 */
    (void)settings_init();

    /* 与真机台架一致的初始数据 */
    sim_set_measurement(19.97670f, 0.018860f, 0.37683f, 0.11800f, 32.5f, 30.0f, 3920, 12345);

    /* ---- 01 启动页（横屏）---- */
    splash_build(lv_screen_active());
    splash_set_progress(45);
    splash_set_progress_text("正在初始化传感器…");
    shot("01_splash");

    /* ---- 01c 启动页 ASCII 阶段（中文字库加载完成前）---- */
    splash_set_cjk(false);
    splash_set_progress_text("BOOTING 45%");
    shot("01c_splash_ascii");
    splash_set_cjk(true);

    /* ---- 01b 启动页（竖屏）：验证进度条居中、不与版本行冲突 ---- */
    lv_obj_clean(lv_screen_active());
    lvgl_port_set_rotation_angle(90);
    sim_step(100);
    splash_build(lv_screen_active());
    splash_set_progress(45);
    splash_set_progress_text("正在初始化传感器…");
    shot("01b_splash_90");
    splash_set_cjk(false);
    splash_set_progress_text("BOOTING 45%");
    shot("01d_splash_ascii_90");
    splash_set_cjk(true);
    lv_obj_clean(lv_screen_active());
    lvgl_port_set_rotation_angle(0);
    sim_step(100);

    /* ---- 三页主界面 ---- */
    ui_nav_build();
    sim_step(200);
    ui_nav_refresh(sim_get_measurement());
    shot("02_measure");

    /* 波形页（左滑切页） */
    swipe_next_page();
    ui_nav_refresh(sim_get_measurement());
    shot("03_wave");

    /* 波形设置滑板（K2 长按等价入口） */
    screen_wave_open_menu();
    sim_step(300);
    shot("04_wave_menu");
    if (screen_wave_menu_is_open()) {
        /* K1 长按 = 退出滑板（与真机按键语义一致） */
        screen_wave_menu_key(BUTTON_ID_BOOT, BUTTON_EVENT_LONG_PRESS_START);
        sim_step(300);
    }

    /* 设置页 */
    ensure_page(2);
    ui_nav_refresh(sim_get_measurement());
    shot("05_settings_home");

    /* ---- 按下态 ---- */
    press_text_snapshot("显示设置", "06_settings_pressed");

    /* ---- 显示设置 ---- */
    open_sub_page("显示设置");
    shot("07_display_settings");
    drag_slider_to_percent(25);
    shot("08_display_bright_low");
    /* 角度遍历：点角度按钮 → RESOLUTION_CHANGED → 三页按新分辨率重建，
     * 二级页随旧页关闭，故每次旋转后重新进入"显示设置"再截图/切下一个角度。 */
    click_text("90°");
    sim_step(400); /* 90° 竖屏 */
    open_sub_page("显示设置");
    shot("09_display_90");
    click_text("180°");
    sim_step(400); /* 180° 横屏倒 */
    open_sub_page("显示设置");
    shot("09b_display_180");
    click_text("270°");
    sim_step(400); /* 270° 竖屏倒 */
    open_sub_page("显示设置");
    shot("09c_display_270");
    click_text("0°");
    sim_step(500); /* 恢复 0° 横屏 */
    ensure_page(2);
    close_subpage_if_open();

    /* ---- 蜂鸣器 ---- */
    open_sub_page("蜂鸣器");
    shot("10_buzzer");
    drag_slider_to_percent(70);
    shot("11_buzzer_volume_70");
    click_text("试听");
    sim_step(200);
    close_subpage_if_open();

    /* ============================================================
     * v0.6.3 需求 2：外部（网页控制台）下发设置 → 设备子页实时同步
     *
     * 真机上"外部改动"由网页 POST /api/config 写入 settings，再由 UI 主循环
     * 的 5Hz 分派调用 screen_settings_refresh() 同步到滑条/数值。模拟器不跑
     * ui.c 主循环，故这里直接调用**同一个** screen_settings_refresh()，
     * 等价地复现"刷新一拍"。
     * ============================================================ */
    {
        /* 44：停「显示设置」页时外部改亮度 → 滑条与数值必须跟随 */
        open_sub_page("显示设置");
        (void)settings_set_lcd_brightness(35);   /* 等价网页 POST lcd_brightness=35 */
        screen_settings_refresh(sim_get_measurement()); /* 等价真机 5Hz 刷新一拍 */
        sim_step(120);
        shot("44_display_remote_bright");
        {
            lv_obj_t *sl = find_slider_rec(lv_screen_active());
            const int v = (sl != NULL) ? (int)lv_slider_get_value(sl) : -1;
            printf("[scene] 显示设置页外部下发后滑条值=%d（期望 35）\n", v);
            if (v != 35) {
                printf("[scene] !! 显示设置页亮度滑条未跟随外部下发值\n");
            }
        }

        /* 46：手指按住滑条期间外部下发不得把滑条拉走；松手后一拍才跟随 */
        {
            lv_obj_t *sl = find_slider_rec(lv_screen_active());
            if (sl == NULL) {
                printf("[scene] !! 找不到亮度滑条，无法验证拖动冲突\n");
            } else {
                lv_slider_set_value(sl, 70, LV_ANIM_OFF);
                lv_obj_add_state(sl, LV_STATE_PRESSED);      /* 模拟手指按住 */
                (void)settings_set_lcd_brightness(20);       /* 远端下发 */
                screen_settings_refresh(sim_get_measurement());
                sim_step(120);
                shot("46_slider_drag_not_overridden");
                const int held = (int)lv_slider_get_value(sl);
                printf("[scene] 按住滑条期间外部下发后滑条值=%d（期望仍为 70）\n", held);
                if (held != 70) {
                    printf("[scene] !! 按住滑条被外部下发值覆盖（拖动冲突）\n");
                }
                lv_obj_remove_state(sl, LV_STATE_PRESSED);   /* 松手 */
                screen_settings_refresh(sim_get_measurement()); /* 松手后一拍 */
                sim_step(120);
                const int after = (int)lv_slider_get_value(sl);
                printf("[scene] 松手后一拍滑条值=%d（期望跟到 20）\n", after);
                if (after != 20) {
                    printf("[scene] !! 松手后未跟随外部下发值\n");
                }
            }
        }
        close_subpage_if_open();

        /* 45：停「蜂鸣器」页时外部改音量 → 滑条与数值必须跟随 */
        open_sub_page("蜂鸣器");
        (void)settings_set_buzzer_volume(25);    /* 等价网页 POST buzzer_volume=25 */
        screen_settings_refresh(sim_get_measurement());
        sim_step(120);
        shot("45_buzzer_remote_volume");
        {
            lv_obj_t *sl = find_slider_rec(lv_screen_active());
            const int v = (sl != NULL) ? (int)lv_slider_get_value(sl) : -1;
            printf("[scene] 蜂鸣器页外部下发后滑条值=%d（期望 25）\n", v);
            if (v != 25) {
                printf("[scene] !! 蜂鸣器响度滑条未跟随外部下发值\n");
            }
        }
        close_subpage_if_open();
    }

    /* ---- WiFi 路线图 ---- */
    open_sub_page("WiFi 与热点");
    shot("12_wifi_roadmap");
    close_subpage_if_open();

    /* ---- 电能统计与清零 ---- */
    open_sub_page("电能统计");
    ui_nav_refresh(sim_get_measurement());
    shot("13_energy");
    click_text("清零统计");
    sim_step(250);
    shot("14_energy_confirm");
    printf("[diag] 确认框弹出: 取消=%p 确定=%p\n", (void *)find_text("取消"),
           (void *)find_text("确定"));
    click_text("确定"); /* 确认清零（v0.6.10 起为红色"确定"的破坏性确认框） */
    sim_step(350);
    /* 【v0.6.10】成功反馈改为轻提示（1.5s 自动消失），不再有"已清零"对话框 */
    printf("[diag] 点确定后: 取消=%p 确定=%p（应为 NULL：成功反馈已改轻提示）\n",
           (void *)find_text("取消"), (void *)find_text("确定"));
    shot("15_energy_cleared"); /* 截到的是屏幕上方那条轻提示 */
    sim_step(1700);            /* 等轻提示自动消失 */
    printf("[diag] 轻提示消失后 layer_children=%d clickable=%d\n",
           (int)lv_obj_get_child_count(lv_layer_top()),
           (int)lv_obj_is_clickable(lv_layer_top()));
    /* 清场回退：若仍有对话框（异常路径）用"点遮罩"关闭 */
    for (int i = 0; i < 3 && lv_obj_get_child_count(lv_layer_top()) > 0; i++) {
        sim_click(275, 230);
        sim_step(250);
        printf("[diag] 遮罩关闭尝试 %d: layer_children=%d\n", i + 1,
               (int)lv_obj_get_child_count(lv_layer_top()));
    }
    ui_nav_refresh(sim_get_measurement());
    shot("16_energy_zeroed");
    close_subpage_if_open();

    /* ---- 关于本机 ---- */
    click_text("关于本机");
    sim_step(250);
    shot("17_about");
    click_text("确定");
    sim_step(250);

    /* ---- 标定向导（电压通道） ---- */
    open_sub_page("测量设置");
    shot("18_calib_menu");
    click_text("电压校准");
    sim_step(300);
    shot("19_calib_edit");
    click_text("＋");
    click_text("＋");
    sim_step(150);
    shot("20_calib_edited");
    click_text("应用校准");
    sim_step(300);
    shot("21_calib_done");
    sim_step(1800); /* 完成提示 1.4s 后自动返回首页 */

    /* ---- 四方向旋转重建走查（测量页 90/180/270 + 竖屏波形页） ---- */
    rotate_to_angle(90, 0);
    ui_nav_refresh(sim_get_measurement());
    shot("22_measure_90");

    rotate_to_angle(180, 0); /* 横屏倒：应与 0° 同布局，内容倒置 */
    ui_nav_refresh(sim_get_measurement());
    shot("28_measure_180");

    rotate_to_angle(270, 0); /* 竖屏倒：四行收窄布局 */
    ui_nav_refresh(sim_get_measurement());
    shot("29_measure_270");

    rotate_to_angle(90, 1); /* 竖屏波形页：图表加高到 166（见 screen_wave 的竖屏几何） */
    ui_nav_refresh(sim_get_measurement());
    shot("30_wave_90");

    /* 恢复 0° 横屏测量页（后续快速菜单场景在横屏执行） */
    rotate_to_angle(0, 0);
    ui_nav_refresh(sim_get_measurement());

    /* ---- 首页快速菜单（全程按键路径验证，不依赖触屏）---- */
    ensure_page(0); /* 回测量页 */
    ui_nav_refresh(sim_get_measurement());

    /* K2 长按打开（真机由 ui_nav 路由；场景直接投递等价事件） */
    ui_nav_handle_key(BUTTON_ID_USER, BUTTON_EVENT_LONG_PRESS_START);
    sim_step(200);
    shot("24_measure_menu"); /* 初始焦点在「清除电能统计数据」行（焦点框为品牌蓝，首次按键后才显示） */

    /* K2 单击：焦点下移到「数据刷新率」行 */
    ui_nav_handle_key(BUTTON_ID_USER, BUTTON_EVENT_SINGLE_CLICK);
    sim_step(150);
    shot("25_measure_menu_focus_rate");

    /* K2 双击：激活焦点行 → 刷新率在 1/5/10/20/30Hz 间循环（当前 5Hz → 10Hz） */
    ui_nav_handle_key(BUTTON_ID_USER, BUTTON_EVENT_DOUBLE_CLICK);
    sim_step(200);
    shot("26_measure_menu_10hz");
    if (ui_get_display_rate_hz() != 10) {
        printf("[scene] !! 按键循环刷新率失败：期望 10Hz，实际 %uHz\n",
               (unsigned)ui_get_display_rate_hz());
    }

    /* K2 单击：焦点回到清除行；K2 双击：【v0.6.8】弹确认框，菜单应自动关闭 */
    ui_nav_handle_key(BUTTON_ID_USER, BUTTON_EVENT_SINGLE_CLICK);
    sim_step(150);
    ui_nav_handle_key(BUTTON_ID_USER, BUTTON_EVENT_DOUBLE_CLICK);
    sim_step(300);
    if (screen_measure_menu_is_open()) {
        printf("[scene] !! 触发清零后菜单未自动关闭\n");
    }
    if (find_text("取消") == NULL || find_text("确定") == NULL) {
        printf("[scene] !! 清零确认框未弹出（v0.6.8 应先二次确认）\n");
    }
    ui_nav_refresh(sim_get_measurement());
    shot("27a_measure_clear_confirm");
    click_text("确定"); /* 确认清零 */
    sim_step(350);
    /* 【v0.6.10】成功反馈是轻提示，1.5s 后自动消失，无需点"确定" */
    sim_step(1700);
    ui_nav_refresh(sim_get_measurement());
    shot("27_measure_after_clear");

    /* ---- v0.6.8 竖屏弹窗自适应验证：确认框不得左右越界（屏宽 240） ---- */
    rotate_to_angle(90, 0); /* 竖屏 240×284 */
    ui_nav_refresh(sim_get_measurement());
    screen_measure_open_menu();
    sim_step(200);
    click_text("清除电能统计数据"); /* 触屏路径 → 弹确认框 */
    sim_step(250);
    shot("47_portrait_clear_confirm");
    {
        lv_obj_t *box = find_text("确定");
        /* 从按钮标签沿父链找到 msgbox 本体，检查其屏幕坐标是否越界 */
        while (box != NULL && !lv_obj_check_type(box, &lv_msgbox_class)) {
            box = lv_obj_get_parent(box);
        }
        if (box == NULL) {
            printf("[scene] !! 竖屏确认框未找到 msgbox\n");
        } else {
            lv_area_t a;
            lv_obj_get_coords(box, &a);
            printf("[scene] 竖屏确认框 x1=%d x2=%d（屏宽 240，期望 0<=x1<x2<=240）\n",
                   (int)a.x1, (int)a.x2);
            if (a.x1 < 0 || a.x2 > 240) {
                printf("[scene] !! 竖屏确认框左右被裁\n");
            }
        }
    }
    click_text("取消"); /* 关闭确认框（不执行清零） */
    sim_step(250);
    rotate_to_angle(0, 0); /* 回到横屏，后续触屏回归按横屏坐标 */
    ui_nav_refresh(sim_get_measurement());

    /* 触屏路径回归：再次打开点档位 + K1 长按关闭 */
    screen_measure_open_menu();
    sim_step(150);
    click_text("30Hz");
    sim_step(200);
    if (ui_get_display_rate_hz() != 30) {
        printf("[scene] !! 触屏切 30Hz 失败\n");
    }
    ui_nav_handle_key(BUTTON_ID_BOOT, BUTTON_EVENT_LONG_PRESS_START); /* K1 长按关闭 */
    sim_step(250);
    ui_nav_refresh(sim_get_measurement());

    /* ---- 收尾：回到设置首页 ---- */
    ensure_page(2);
    ui_nav_refresh(sim_get_measurement());
    shot("23_settings_final");

    /* ============================================================
     * v0.6.0 新增场景：WiFi 页改版 + 状态栏 WiFi 图标 + 数字键盘
     * ============================================================ */

    /* ---- WiFi 页：模式三档 + 扫描列表 + 密码键盘 ---- */
    ensure_page(2);
    open_sub_page("WiFi 与热点");
    shot("31_wifi_page"); /* 状态行 + 自动/仅 STA/热点 三档 + 搜索/忘记 + 列表占位 */

    click_text("仅 STA");
    sim_step(200);
    shot("32_wifi_mode_sta"); /* 高亮切到「仅 STA」（mock 同时把状态改为连接中） */
    click_text("热点");
    sim_step(200);
    shot("33_wifi_mode_ap"); /* 高亮切到「热点」，mock 状态变配网模式 */
    click_text("自动");
    sim_step(200);

    click_text("搜索 Wi-Fi");
    mock_wifi_scan_finish(); /* 模拟 SCAN_DONE：让 300ms 轮询定时器收尾 */
    sim_step(450);
    shot("34_wifi_scan_list"); /* 5 条热点，按 RSSI 降序，含「加密」标记与信号条 */

    click_text("XT60-Lab"); /* 点选某一行 → 打开密码输入浮层（含 lv_keyboard） */
    sim_step(250);
    shot("35_wifi_passkey");
    click_text("取消"); /* 关闭浮层（K1 亦可） */
    sim_step(200);
    close_subpage_if_open();
    sim_step(150);

    /* ---- v0.6.3 需求 1：竖屏下的扫描页布局 ----
     * 横屏 240px 高时列表约 138px（可见 3 行），竖屏 284px 高时约 182px（可见 4 行）。
     * 截图用于确认"重扫按钮移入标题栏"后列表确实吃到了更多高度。 */
    rotate_to_angle(90, 2); /* 转 90° 竖屏（240×284） */
    ensure_page(2);
    open_sub_page("WiFi 与热点");
    mock_wifi_set_scan_list(5);
    click_text("搜索 Wi-Fi");
    mock_wifi_scan_finish(); /* 模拟 SCAN_DONE */
    sim_step(450);
    shot("43_wifi_scan_portrait"); /* 竖屏扫描页：标题栏右侧「重新扫描」+ 列表 */
    close_subpage_if_open();
    sim_step(150);
    rotate_to_angle(0, 2); /* 恢复 0° 横屏 */
    ensure_page(2);
    close_subpage_if_open();

    /* ---- 状态栏 WiFi 图标四态（测量页截图即可看到状态栏） ---- */
    ensure_page(0);
    mock_wifi_set_state(WIFI_MANAGER_STATE_CONNECTED);
    mock_wifi_set_rssi(-52); /* 强信号（≥-60dBm）→ 绿色图标 */
    ui_nav_refresh(sim_get_measurement());
    sim_step(250);
    shot("36_wifi_bar_connected");
    mock_wifi_set_rssi(-85); /* 很差信号（<-80dBm）→ 红色图标 */
    ui_nav_refresh(sim_get_measurement());
    sim_step(250);
    shot("37_wifi_bar_weak");
    mock_wifi_set_state(WIFI_MANAGER_STATE_AP_MODE);
    ui_nav_refresh(sim_get_measurement());
    sim_step(250);
    shot("38_wifi_bar_ap"); /* 配网热点 → 蓝色图标 + "AP" 徽标 */
    mock_wifi_set_state(WIFI_MANAGER_STATE_FAILED);
    ui_nav_refresh(sim_get_measurement());
    sim_step(250);
    shot("39_wifi_bar_off"); /* 未连接/失败 → 灰色图标 + 斜杠 */
    /* 还原成"已连接"给后续场景 */
    mock_wifi_set_state(WIFI_MANAGER_STATE_CONNECTED);
    mock_wifi_set_rssi(-52);
    ui_nav_refresh(sim_get_measurement());
    sim_step(200);

    /* ---- 告警设置：点击数值 → 数字键盘弹窗 → 确定写回 ---- */
    ensure_page(2);
    open_sub_page("告警设置");
    shot("40_alarm_page"); /* 三阈值数值标签带下划线（可点击提示） */
    click_text("15.00 V"); /* 点"过压"数值 → 数字键盘（NUMBER 模式） */
    sim_step(250);
    shot("41_alarm_numkey");
    click_text("确定");
    sim_step(250);
    shot("42_alarm_after_input");
    close_subpage_if_open();
    sim_step(150);

    /* ---- v0.6.9 告警上限（90V / 70A / 6300W）显示不溢出 ---- */
    {
        settings_alarm_t max_alm = {
            .v_en = 1,
            .i_en = 1,
            .p_en = 1,
            .v_limit = 90.0f,
            .i_limit = 70.0f,
            .p_limit = 6300.0f,
        };
        (void)settings_set_alarm(&max_alm);
        open_sub_page("告警设置");
        shot("40b_alarm_max"); /* 检查 "90.00 V" / "70.00 A" 显示 */
        scroll_all_to_bottom(lv_screen_active());
        sim_step(200);
        shot("40c_alarm_max_bottom"); /* 检查 "6300 W" 在 72px 数值标签内不被裁 */
        close_subpage_if_open();
        /* 还原默认值，避免影响后续场景 */
        settings_alarm_t def_alm = {
            .v_en = 0,
            .i_en = 0,
            .p_en = 0,
            .v_limit = 15.0f,
            .i_limit = 5.0f,
            .p_limit = 50.0f,
        };
        (void)settings_set_alarm(&def_alm);
        sim_step(150);
    }

    /* 收尾回到设置首页（与旧场景一致，便于人工对照 23_settings_final） */
    ensure_page(2);
    ui_nav_refresh(sim_get_measurement());

    printf("=== 场景执行完成 ===\n");
}

/* ============================================================
 * 触控目标自检（v0.6.10 UI 规范化）
 * ------------------------------------------------------------
 * 遍历当前屏幕上所有「可点击且可见」的对象，报告宽或高小于 40px
 * （≈5.0mm @203PPI）的目标。滑条/开关本体视觉尺寸小但已用
 * lv_obj_set_ext_click_area() 外扩热区，单独列为"已外扩"不计入违规。
 * 纯信息输出，不影响场景告警计数。
 * ============================================================ */
#define AUDIT_MIN_PX 40

static void audit_rec(lv_obj_t *o, int *total, int *bad, int *ext)
{
    if (o == NULL || lv_obj_is_hidden(o)) {
        return;
    }
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE)) {
        int w = (int)lv_obj_get_width(o);
        int h = (int)lv_obj_get_height(o);
        (*total)++;
        const bool is_slider = lv_obj_check_type(o, &lv_slider_class);
        const bool is_switch = lv_obj_check_type(o, &lv_switch_class);
        if (w < AUDIT_MIN_PX || h < AUDIT_MIN_PX) {
            if (is_slider || is_switch) {
                (*ext)++;
            } else {
                (*bad)++;
                const char *txt = "";
                if (lv_obj_check_type(o, &lv_label_class)) {
                    txt = lv_label_get_text(o);
                } else if (lv_obj_get_child_count(o) > 0) {
                    lv_obj_t *c0 = lv_obj_get_child(o, 0);
                    if (c0 != NULL && lv_obj_check_type(c0, &lv_label_class)) {
                        txt = lv_label_get_text(c0);
                    }
                }
                printf("[audit] 小触控目标 %dx%d  text=\"%s\"\n", w, h, txt);
            }
        }
    }
    uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < n; i++) {
        audit_rec(lv_obj_get_child(o, i), total, bad, ext);
    }
}

void sim_audit_touch_targets(void)
{
    int total = 0, bad = 0, ext = 0;
    audit_rec(lv_screen_active(), &total, &bad, &ext);
    printf("[audit] 可点击对象 %d 个；小于 %dpx 的 %d 个（违规），%d 个为滑条/开关（已外扩热区）\n",
           total, AUDIT_MIN_PX, bad, ext);
}