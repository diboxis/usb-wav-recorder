#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "board.h"
#include "recorder.h"
#include "storage.h"

static const char *TAG = "ui";

/* -------------------------------- Colours -------------------------------- */
#define COL_BG      lv_color_hex(0x0E1217)
#define COL_PANEL   lv_color_hex(0x1C232C)
#define COL_TEXT    lv_color_hex(0xE8EEF4)
#define COL_DIM     lv_color_hex(0x7D8A99)
#define COL_RED     lv_color_hex(0xE5484D)
#define COL_DKRED   lv_color_hex(0x7A2326)
#define COL_GREEN   lv_color_hex(0x30A46C)
#define COL_YELLOW  lv_color_hex(0xF5C542)
#define COL_ORANGE  lv_color_hex(0xF76B15)
#define COL_BLUE    lv_color_hex(0x3E63DD)

/* ------------------------------- UI objects ------------------------------- */
static lv_obj_t *scr_main, *scr_files;
static lv_obj_t *lbl_usb, *lbl_sd, *lbl_mode, *lbl_time, *lbl_dur, *lbl_file, *lbl_fmt, *lbl_msg;
static lv_obj_t *bar_l, *bar_r, *lbl_db_l, *lbl_db_r;
static lv_obj_t *sld_pos, *btn_prev, *btn_next;
static lv_obj_t *btn_rec, *lbl_rec, *btn_play, *lbl_play, *btn_files;
static lv_obj_t *list_cont, *lbl_files_title;

/* ---------------------------------- State ---------------------------------- */
static rec_status_t s_last;                 /* last status seen by the tick */
static rec_file_t   s_files[STORAGE_MAX_FILES];
static int          s_nfiles;
static int          s_sel = -1;
static char         s_sel_name[16];
static uint32_t     s_files_rev = 0xFFFFFFFFu;
static char         s_seen_saved[16];
static int          s_del_idx = -1;

/* meter state */
static int      s_disp_l, s_disp_r;          /* displayed bar value 0..100 */
static int      s_zone_l = -1, s_zone_r = -1;
static float    s_hold_l = -90.0f, s_hold_r = -90.0f;
static uint32_t s_hold_l_ts, s_hold_r_ts;

/* ---------------------------------- Helpers ---------------------------------- */
static void set_txt(lv_obj_t *l, const char *t)
{
    if (strcmp(lv_label_get_text(l), t) != 0) {
        lv_label_set_text(l, t);
    }
}

static void set_text_col(lv_obj_t *o, lv_color_t c)
{
    if (lv_obj_get_style_text_color(o, LV_PART_MAIN).full != c.full) {
        lv_obj_set_style_text_color(o, c, 0);
    }
}

static void set_text_font(lv_obj_t *o, const lv_font_t *f)
{
    if (lv_obj_get_style_text_font(o, LV_PART_MAIN) != f) {
        lv_obj_set_style_text_font(o, f, 0);
    }
}

static void fmt_time(char *out, size_t n, uint32_t ms)
{
    uint32_t s = ms / 1000;
    snprintf(out, n, "%02u:%02u:%02u", (unsigned)(s / 3600), (unsigned)((s / 60) % 60), (unsigned)(s % 60));
}

static float peak_to_db(int peak)
{
    if (peak <= 0) {
        return -90.0f;
    }
    return 20.0f * log10f((float)peak / 32768.0f);
}

static int db_to_pct(float db)
{
    float p = (db + 60.0f) * (100.0f / 60.0f);
    if (p < 0) { p = 0; }
    if (p > 100) { p = 100; }
    return (int)p;
}

static int zone_of(int pct)
{
    return pct >= 95 ? 2 : (pct >= 80 ? 1 : 0);   /* > -3 dB red, > -12 dB yellow */
}

static lv_color_t zone_color(int z)
{
    return z == 2 ? COL_RED : (z == 1 ? COL_YELLOW : COL_GREEN);
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t col)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, col, 0);
    return l;
}

static lv_obj_t *make_btn(lv_obj_t *parent, int w, int h, lv_color_t bg, int radius, const char *txt,
                          const lv_font_t *font, lv_obj_t **out_label)
{
    lv_obj_t *b = lv_btn_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, bg, 0);
    lv_obj_set_style_radius(b, radius, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, COL_TEXT, 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    if (out_label) {
        *out_label = l;
    }
    return b;
}

static void style_screen(lv_obj_t *scr)
{
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(scr, COL_TEXT, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
}

/* ------------------------------ File selection ------------------------------ */
static void select_index(int idx)
{
    if (idx < 0 || idx >= s_nfiles) {
        s_sel = -1;
        s_sel_name[0] = '\0';
        return;
    }
    s_sel = idx;
    strlcpy(s_sel_name, s_files[idx].name, sizeof(s_sel_name));
}

static void rescan_files(void)
{
    s_nfiles = storage_list(s_files, STORAGE_MAX_FILES);
    int found = -1;
    for (int i = 0; i < s_nfiles; i++) {
        if (s_sel_name[0] && strcmp(s_files[i].name, s_sel_name) == 0) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        found = s_nfiles > 0 ? 0 : -1;      /* default: newest recording */
    }
    select_index(found);
}

/* ------------------------------- Files screen ------------------------------- */
static void show_main(void)
{
    lv_scr_load(scr_main);
}

static void on_back(lv_event_t *e)
{
    (void)e;
    show_main();
}

static void refresh_list(void);

static void do_delete(int idx)
{
    if (idx < 0 || idx >= s_nfiles) {
        return;
    }
    char name[16];
    strlcpy(name, s_files[idx].name, sizeof(name));

    /* A file that is being played is open: stop playback first */
    rec_status_t st;
    recorder_get_status(&st);
    if ((st.mode == MODE_PLAYING || st.mode == MODE_PAUSED) && strcmp(st.file, name) == 0) {
        recorder_cmd_stop();
        for (int i = 0; i < 40; i++) {
            vTaskDelay(pdMS_TO_TICKS(50));
            recorder_get_status(&st);
            if (st.mode == MODE_IDLE) {
                break;
            }
        }
    }
    if (storage_delete(name) != ESP_OK) {
        ESP_LOGW(TAG, "delete %s failed", name);
    }
    recorder_notify_files_changed();
    if (strcmp(name, s_sel_name) == 0) {
        s_sel_name[0] = '\0';
    }
    rescan_files();
    refresh_list();
}

static void on_msgbox(lv_event_t *e)
{
    lv_obj_t *mb = lv_event_get_current_target(e);
    uint16_t id = lv_msgbox_get_active_btn(mb);
    if (id == 0) {
        do_delete(s_del_idx);
    }
    s_del_idx = -1;
    lv_msgbox_close(mb);
}

static void on_trash(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_nfiles) {
        return;
    }
    s_del_idx = idx;
    char text[40];
    snprintf(text, sizeof(text), "%s", s_files[idx].name);
    static const char *btns[] = {"Delete", "Cancel", ""};
    lv_obj_t *mb = lv_msgbox_create(NULL, "Delete file?", text, btns, false);
    lv_obj_set_width(mb, 150);
    lv_obj_add_event_cb(mb, on_msgbox, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_center(mb);
}

static void on_row(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_nfiles) {
        return;
    }
    select_index(idx);
    recorder_cmd_play(s_files[idx].name);
    show_main();
}

static void refresh_list(void)
{
    lv_obj_clean(list_cont);

    char buf[48];
    snprintf(buf, sizeof(buf), "Recordings (%d)", s_nfiles);
    lv_label_set_text(lbl_files_title, buf);

    if (s_nfiles == 0) {
        lv_obj_t *l = make_label(list_cont, &lv_font_montserrat_14, COL_DIM);
        lv_label_set_text(l, "No recordings yet");
        return;
    }

    for (int i = 0; i < s_nfiles; i++) {
        const rec_file_t *f = &s_files[i];
        lv_obj_t *row = lv_obj_create(list_cont);
        lv_obj_set_size(row, LV_PCT(100), 46);
        lv_obj_set_style_pad_all(row, 5, 0);
        lv_obj_set_style_radius(row, 6, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_bg_color(row, i == s_sel ? COL_BLUE : COL_PANEL, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(row, on_row, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        uint32_t secs = f->dur_ms / 1000;
        unsigned mb10 = (unsigned)((uint64_t)f->size * 10 / (1024 * 1024));
        char info[48];
        snprintf(info, sizeof(info), "%s\n%02u:%02u  %u.%u MB", f->name,
                 (unsigned)(secs / 60), (unsigned)(secs % 60), mb10 / 10, mb10 % 10);
        lv_obj_t *l = make_label(row, &lv_font_montserrat_14, COL_TEXT);
        lv_label_set_text(l, info);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);

        lv_obj_t *t = make_label(row, &lv_font_montserrat_20, COL_RED);
        lv_label_set_text(t, LV_SYMBOL_TRASH);
        lv_obj_align(t, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(t, 12);
        lv_obj_add_event_cb(t, on_trash, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
}

static void on_files(lv_event_t *e)
{
    (void)e;
    rescan_files();
    refresh_list();
    lv_scr_load(scr_files);
}

static void build_files(void)
{
    scr_files = lv_obj_create(NULL);
    style_screen(scr_files);

    lv_obj_t *back = make_btn(scr_files, 44, 28, COL_PANEL, 6, LV_SYMBOL_LEFT, &lv_font_montserrat_16, NULL);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 4, 4);
    lv_obj_add_event_cb(back, on_back, LV_EVENT_CLICKED, NULL);

    lbl_files_title = make_label(scr_files, &lv_font_montserrat_16, COL_TEXT);
    lv_label_set_text(lbl_files_title, "Recordings");
    lv_obj_align(lbl_files_title, LV_ALIGN_TOP_LEFT, 54, 9);

    list_cont = lv_obj_create(scr_files);
    lv_obj_set_size(list_cont, LCD_H_RES, LCD_V_RES - 38);
    lv_obj_set_pos(list_cont, 0, 38);
    lv_obj_set_flex_flow(list_cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list_cont, LV_DIR_VER);
    lv_obj_set_style_pad_all(list_cont, 4, 0);
    lv_obj_set_style_pad_row(list_cont, 4, 0);
    lv_obj_set_style_bg_opa(list_cont, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list_cont, 0, 0);
    lv_obj_set_style_radius(list_cont, 0, 0);
}

/* -------------------------------- Main screen -------------------------------- */
static void on_rec(lv_event_t *e)
{
    (void)e;
    if (s_last.mode == MODE_IDLE) {
        recorder_cmd_record();
    } else {
        recorder_cmd_stop();        /* stops recording or playback */
    }
}

static void on_play(lv_event_t *e)
{
    (void)e;
    if (s_last.mode == MODE_PLAYING || s_last.mode == MODE_PAUSED) {
        recorder_cmd_pause_toggle();
    } else if (s_last.mode == MODE_IDLE && s_sel_name[0]) {
        recorder_cmd_play(s_sel_name);
    }
}

static void step_selection(int delta)      /* +1 = older, -1 = newer */
{
    if (s_nfiles == 0 || s_last.mode == MODE_RECORDING) {
        return;
    }
    int idx = s_sel + delta;
    if (idx < 0 || idx >= s_nfiles) {
        return;
    }
    select_index(idx);
    if (s_last.mode == MODE_PLAYING || s_last.mode == MODE_PAUSED) {
        recorder_cmd_play(s_sel_name);
    }
}

static void on_prev(lv_event_t *e) { (void)e; step_selection(+1); }
static void on_next(lv_event_t *e) { (void)e; step_selection(-1); }

static void on_seek(lv_event_t *e)
{
    (void)e;
    if (s_last.dur_ms == 0) {
        return;
    }
    uint32_t v = (uint32_t)lv_slider_get_value(sld_pos);
    recorder_cmd_seek((uint32_t)(((uint64_t)v * s_last.dur_ms) / 1000ULL));
}

static void build_main(void)
{
    scr_main = lv_obj_create(NULL);
    style_screen(scr_main);

    /* status bar */
    lbl_usb = make_label(scr_main, &lv_font_montserrat_12, COL_DIM);
    lv_label_set_text(lbl_usb, LV_SYMBOL_USB " --");
    lv_obj_align(lbl_usb, LV_ALIGN_TOP_LEFT, 6, 5);
    lbl_sd = make_label(scr_main, &lv_font_montserrat_12, COL_DIM);
    lv_label_set_text(lbl_sd, LV_SYMBOL_SD_CARD " --");
    lv_obj_align(lbl_sd, LV_ALIGN_TOP_RIGHT, -6, 5);

    /* mode + time */
    lbl_mode = make_label(scr_main, &lv_font_montserrat_16, COL_DIM);
    lv_label_set_text(lbl_mode, "STARTING");
    lv_obj_align(lbl_mode, LV_ALIGN_TOP_MID, 0, 26);

    lbl_time = make_label(scr_main, &lv_font_montserrat_28, COL_TEXT);
    lv_label_set_text(lbl_time, "00:00:00");
    lv_obj_align(lbl_time, LV_ALIGN_TOP_MID, 0, 50);

    lbl_dur = make_label(scr_main, &lv_font_montserrat_12, COL_DIM);
    lv_label_set_text(lbl_dur, "");
    lv_obj_align(lbl_dur, LV_ALIGN_TOP_MID, 0, 86);

    lbl_file = make_label(scr_main, &lv_font_montserrat_14, COL_TEXT);
    lv_label_set_long_mode(lbl_file, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(lbl_file, 160);
    lv_obj_set_style_text_align(lbl_file, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(lbl_file, "-");
    lv_obj_align(lbl_file, LV_ALIGN_TOP_MID, 0, 102);

    lbl_fmt = make_label(scr_main, &lv_font_montserrat_12, COL_DIM);
    lv_label_set_text(lbl_fmt, "");
    lv_obj_align(lbl_fmt, LV_ALIGN_TOP_MID, 0, 122);

    /* level meters */
    const int bar_x = 22, bar_w = 106;
    lv_obj_t *tl = make_label(scr_main, &lv_font_montserrat_12, COL_DIM);
    lv_label_set_text(tl, "L");
    lv_obj_align(tl, LV_ALIGN_TOP_LEFT, 8, 146);
    lv_obj_t *tr = make_label(scr_main, &lv_font_montserrat_12, COL_DIM);
    lv_label_set_text(tr, "R");
    lv_obj_align(tr, LV_ALIGN_TOP_LEFT, 8, 166);

    lv_obj_t **bars[2] = { &bar_l, &bar_r };
    lv_obj_t **dbs[2] = { &lbl_db_l, &lbl_db_r };
    for (int i = 0; i < 2; i++) {
        int y = 146 + i * 20;
        lv_obj_t *b = lv_bar_create(scr_main);
        lv_obj_set_size(b, bar_w, 12);
        lv_obj_set_pos(b, bar_x, y);
        lv_bar_set_range(b, 0, 100);
        lv_bar_set_value(b, 0, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(b, COL_PANEL, LV_PART_MAIN);
        lv_obj_set_style_radius(b, 3, LV_PART_MAIN);
        lv_obj_set_style_radius(b, 3, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(b, COL_GREEN, LV_PART_INDICATOR);
        *bars[i] = b;

        lv_obj_t *d = make_label(scr_main, &lv_font_montserrat_12, COL_DIM);
        lv_label_set_text(d, "--");
        lv_obj_set_pos(d, bar_x + bar_w + 6, y - 1);
        *dbs[i] = d;
    }

    /* prev / position slider / next */
    btn_prev = make_btn(scr_main, 34, 26, COL_PANEL, 6, LV_SYMBOL_PREV, &lv_font_montserrat_14, NULL);
    lv_obj_align(btn_prev, LV_ALIGN_TOP_LEFT, 6, 190);
    lv_obj_add_event_cb(btn_prev, on_prev, LV_EVENT_CLICKED, NULL);
    btn_next = make_btn(scr_main, 34, 26, COL_PANEL, 6, LV_SYMBOL_NEXT, &lv_font_montserrat_14, NULL);
    lv_obj_align(btn_next, LV_ALIGN_TOP_RIGHT, -6, 190);
    lv_obj_add_event_cb(btn_next, on_next, LV_EVENT_CLICKED, NULL);

    sld_pos = lv_slider_create(scr_main);
    lv_obj_set_size(sld_pos, 72, 8);
    lv_obj_align(sld_pos, LV_ALIGN_TOP_MID, 0, 199);
    lv_slider_set_range(sld_pos, 0, 1000);
    lv_obj_set_ext_click_area(sld_pos, 12);
    lv_obj_set_style_bg_color(sld_pos, COL_PANEL, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sld_pos, COL_BLUE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sld_pos, COL_TEXT, LV_PART_KNOB);
    lv_obj_add_event_cb(sld_pos, on_seek, LV_EVENT_RELEASED, NULL);
    lv_obj_add_flag(sld_pos, LV_OBJ_FLAG_HIDDEN);

    /* message line */
    lbl_msg = make_label(scr_main, &lv_font_montserrat_12, COL_DIM);
    lv_label_set_long_mode(lbl_msg, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(lbl_msg, 162);
    lv_obj_set_style_text_align(lbl_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(lbl_msg, "");
    lv_obj_align(lbl_msg, LV_ALIGN_TOP_MID, 0, 226);

    /* buttons */
    btn_play = make_btn(scr_main, 50, 50, COL_GREEN, LV_RADIUS_CIRCLE, LV_SYMBOL_PLAY, &lv_font_montserrat_20, &lbl_play);
    lv_obj_align(btn_play, LV_ALIGN_BOTTOM_LEFT, 12, -10);
    lv_obj_add_event_cb(btn_play, on_play, LV_EVENT_CLICKED, NULL);

    btn_rec = make_btn(scr_main, 62, 62, COL_RED, LV_RADIUS_CIRCLE, "REC", &lv_font_montserrat_16, &lbl_rec);
    lv_obj_align(btn_rec, LV_ALIGN_BOTTOM_MID, 0, -4);
    lv_obj_add_event_cb(btn_rec, on_rec, LV_EVENT_CLICKED, NULL);

    btn_files = make_btn(scr_main, 50, 50, COL_BLUE, LV_RADIUS_CIRCLE, LV_SYMBOL_LIST, &lv_font_montserrat_20, NULL);
    lv_obj_align(btn_files, LV_ALIGN_BOTTOM_RIGHT, -12, -10);
    lv_obj_add_event_cb(btn_files, on_files, LV_EVENT_CLICKED, NULL);
}

/* ------------------------------ Periodic update ------------------------------ */
static void update_meter(lv_obj_t *bar, lv_obj_t *lbl, int peak, int *disp, int *zone, float *hold, uint32_t *hold_ts)
{
    float db = peak_to_db(peak);
    int pct = db_to_pct(db);
    if (pct >= *disp) {
        *disp = pct;
    } else {
        *disp -= 3;
        if (*disp < pct) { *disp = pct; }
    }
    lv_bar_set_value(bar, *disp, LV_ANIM_OFF);

    int z = zone_of(*disp);
    if (z != *zone) {
        *zone = z;
        lv_obj_set_style_bg_color(bar, zone_color(z), LV_PART_INDICATOR);
    }

    uint32_t now = lv_tick_get();
    if (db >= *hold || lv_tick_elaps(*hold_ts) > 1500) {
        *hold = db;
        *hold_ts = now;
    }
    char t[12];
    if (*hold <= -89.0f) {
        snprintf(t, sizeof(t), "--");
    } else {
        snprintf(t, sizeof(t), "%d", (int)lroundf(*hold));
    }
    set_txt(lbl, t);
    set_text_col(lbl, *hold > -3.0f ? COL_RED : COL_DIM);
}

static void ui_tick(lv_timer_t *timer)
{
    (void)timer;
    rec_status_t st;
    recorder_get_status(&st);

    /* keep the file list in sync with the card */
    if (st.files_rev != s_files_rev) {
        s_files_rev = st.files_rev;
        if (st.last_saved[0] && strcmp(st.last_saved, s_seen_saved) != 0) {
            strlcpy(s_seen_saved, st.last_saved, sizeof(s_seen_saved));
            strlcpy(s_sel_name, st.last_saved, sizeof(s_sel_name));   /* select the new recording */
        }
        rescan_files();
        if (lv_scr_act() == scr_files) {
            refresh_list();
        }
    }
    s_last = st;

    char buf[64];
    const bool blink = ((lv_tick_get() / 500) & 1) != 0;

    /* status bar */
    if (st.usb_in) {
        snprintf(buf, sizeof(buf), LV_SYMBOL_USB " IN%s", st.usb_out ? "/OUT" : "");
    } else {
        snprintf(buf, sizeof(buf), LV_SYMBOL_USB " --");
    }
    set_txt(lbl_usb, buf);
    set_text_col(lbl_usb, st.usb_in ? COL_GREEN : COL_ORANGE);

    if (!st.sd_ok) {
        snprintf(buf, sizeof(buf), LV_SYMBOL_SD_CARD " none");
    } else if (st.sd_free_bytes >= 1000000000ULL) {
        unsigned g10 = (unsigned)(st.sd_free_bytes / 100000000ULL);
        snprintf(buf, sizeof(buf), LV_SYMBOL_SD_CARD " %u.%uG", g10 / 10, g10 % 10);
    } else {
        snprintf(buf, sizeof(buf), LV_SYMBOL_SD_CARD " %uM", (unsigned)(st.sd_free_bytes / 1000000ULL));
    }
    set_txt(lbl_sd, buf);
    set_text_col(lbl_sd, st.sd_ok ? COL_TEXT : COL_RED);

    /* mode */
    const char *mode_txt;
    lv_color_t mode_col;
    switch (st.mode) {
    case MODE_RECORDING:
        mode_txt = "REC";
        mode_col = blink ? COL_RED : COL_DKRED;
        break;
    case MODE_PLAYING:
        mode_txt = LV_SYMBOL_PLAY " PLAY";
        mode_col = COL_BLUE;
        break;
    case MODE_PAUSED:
        mode_txt = LV_SYMBOL_PAUSE " PAUSE";
        mode_col = COL_YELLOW;
        break;
    default:
        if (st.usb_in) {
            mode_txt = "READY";
            mode_col = COL_GREEN;
        } else {
            mode_txt = "NO USB AUDIO";
            mode_col = COL_ORANGE;
        }
        break;
    }
    set_txt(lbl_mode, mode_txt);
    set_text_col(lbl_mode, mode_col);

    /* time / duration / file / format */
    char tbuf[16];
    fmt_time(tbuf, sizeof(tbuf), st.mode == MODE_IDLE ? 0 : st.pos_ms);
    set_txt(lbl_time, tbuf);

    if (st.mode == MODE_PLAYING || st.mode == MODE_PAUSED) {
        char d[16];
        fmt_time(d, sizeof(d), st.dur_ms);
        snprintf(buf, sizeof(buf), "/ %s", d);
    } else if (st.mode == MODE_IDLE && s_sel >= 0) {
        char d[16];
        fmt_time(d, sizeof(d), s_files[s_sel].dur_ms);
        snprintf(buf, sizeof(buf), "length %s", d);
    } else {
        buf[0] = '\0';
    }
    set_txt(lbl_dur, buf);

    if (st.mode != MODE_IDLE) {
        set_txt(lbl_file, st.file);
    } else {
        set_txt(lbl_file, s_sel_name[0] ? s_sel_name : "-");
    }

    if (st.mode == MODE_RECORDING && st.overrun) {
        set_txt(lbl_fmt, "AUDIO DROPPED!");
        set_text_col(lbl_fmt, COL_RED);
    } else {
        if (st.usb_in) {
            unsigned r = (unsigned)st.rate;
            snprintf(buf, sizeof(buf), "%u.%u kHz  16 bit  %s", r / 1000, (r % 1000) / 100,
                     st.channels == 1 ? "MONO" : "STEREO");
        } else {
            buf[0] = '\0';
        }
        set_txt(lbl_fmt, buf);
        set_text_col(lbl_fmt, COL_DIM);
    }

    /* meters */
    update_meter(bar_l, lbl_db_l, st.peak_l, &s_disp_l, &s_zone_l, &s_hold_l, &s_hold_l_ts);
    update_meter(bar_r, lbl_db_r, st.peak_r, &s_disp_r, &s_zone_r, &s_hold_r, &s_hold_r_ts);

    /* position slider only while playing */
    if (st.mode == MODE_PLAYING || st.mode == MODE_PAUSED) {
        lv_obj_clear_flag(sld_pos, LV_OBJ_FLAG_HIDDEN);
        if (!lv_slider_is_dragged(sld_pos) && st.dur_ms > 0) {
            lv_slider_set_value(sld_pos, (int32_t)(((uint64_t)st.pos_ms * 1000ULL) / st.dur_ms), LV_ANIM_OFF);
        }
    } else {
        lv_obj_add_flag(sld_pos, LV_OBJ_FLAG_HIDDEN);
    }

    /* buttons */
    set_txt(lbl_rec, st.mode == MODE_IDLE ? "REC" : LV_SYMBOL_STOP);
    set_text_font(lbl_rec, st.mode == MODE_IDLE ? &lv_font_montserrat_16 : &lv_font_montserrat_20);
    set_txt(lbl_play, st.mode == MODE_PLAYING ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);

    /* message line */
    set_txt(lbl_msg, st.msg);
}

/* ---------------------------------- Init ---------------------------------- */
esp_err_t ui_init(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t panel, esp_lcd_touch_handle_t touch)
{
    const lvgl_port_cfg_t lvgl_cfg = {
        .task_priority = 4,
        .task_stack = 10 * 1024,
        .task_affinity = -1,
        .task_max_sleep_ms = 500,
        .timer_period_ms = 5,
    };
    ESP_RETURN_ON_ERROR(lvgl_port_init(&lvgl_cfg), TAG, "lvgl port");

    lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io,
        .panel_handle = panel,
        .buffer_size = LCD_H_RES * LCD_DRAW_LINES,
        .double_buffer = true,
        .hres = LCD_H_RES,
        .vres = LCD_V_RES,
        .monochrome = false,
        .rotation = {
            .swap_xy = false,
            .mirror_x = false,
            .mirror_y = false,
        },
        .flags = {
            .buff_dma = true,
            .buff_spiram = false,
        },
    };
    lv_disp_t *disp = lvgl_port_add_disp(&disp_cfg);
    ESP_RETURN_ON_FALSE(disp, ESP_FAIL, TAG, "add display");

    const lvgl_port_touch_cfg_t touch_cfg = {
        .disp = disp,
        .handle = touch,
    };
    ESP_RETURN_ON_FALSE(lvgl_port_add_touch(&touch_cfg), ESP_FAIL, TAG, "add touch");

    if (lvgl_port_lock(0)) {
        build_files();
        build_main();
        lv_scr_load(scr_main);
        lv_timer_create(ui_tick, 40, NULL);
        lvgl_port_unlock();
    }
    board_backlight_set(100);
    return ESP_OK;
}
