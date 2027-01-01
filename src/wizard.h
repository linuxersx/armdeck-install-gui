// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <lvgl.h>
#include "installer_cli.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

enum class PadFamily { Xbox, PlayStation, Switch };

class Wizard {
public:
    Wizard(int width, int height, lv_font_t *font_small, lv_font_t *font_body,
           lv_font_t *font_row, lv_font_t *font_title, lv_font_t *font_hero);
    ~Wizard();

    void build();
    void tick();
    void onKey(int key, const char *text = nullptr); // LV_KEY_* / SDL key mapping via constants
    void textInput(const char *text);
    void setPadFamily(PadFamily f);
    void setControllerInfo(bool present, const std::string &name);
    void setQuitCallback(std::function<void()> cb) { m_quit = std::move(cb); }

    enum Key { K_UP = 1, K_DOWN, K_LEFT, K_RIGHT, K_OK, K_BACK, K_BACKSPACE };
    void clickObject(lv_obj_t *obj);
    void textChangedObject(lv_obj_t *obj);
    void editObject(lv_obj_t *obj);

private:
    enum Page { PageWelcome, PageDisk, PageProbe, PageAndroid, PagePersonal, PageSizes, PageConfirm, PageInstall, PageCount };
    enum class FKind { Button, Row, Text, Spin };

    struct FocusItem {
        lv_obj_t *obj = nullptr;
        FKind kind = FKind::Button;
        bool enabled = true;
        std::function<void()> on_ok;
        std::function<void(int)> on_adj;
        std::function<void()> on_edit;
    };

    struct DiskInfo {
        std::string path, bus, model, serial, userdata, warnings;
        long long size = 0;
        bool removable = false, mounted = false, is_root = false;
        bool has_userdata = false, installed = false, recommended = false;
    };

    int px(int v) const;
    lv_obj_t *mk_obj(lv_obj_t *parent);
    lv_obj_t *mk_label(lv_obj_t *parent, const std::string &text, lv_font_t *font,
                       uint32_t color, bool wrap = true);
    lv_obj_t *mk_panel(lv_obj_t *parent);
    lv_obj_t *mk_button(lv_obj_t *parent, const std::string &text,
                        std::function<void()> cb, bool primary = false,
                        int width = 0);
    lv_obj_t *mk_scroll_page();
    lv_obj_t *mk_row(lv_obj_t *parent);
    int textW(lv_font_t *font, const std::string &text) const;
    lv_obj_t *mk_spin_row(lv_obj_t *parent, const std::string &label,
                          int *value, int minv, int maxv, const char *unit,
                          std::function<void()> onChange);
    lv_obj_t *mk_text_area(lv_obj_t *parent, const std::string &placeholder,
                           const std::string &text, int maxlen);
    lv_obj_t *mk_selector_row(lv_obj_t *parent, const std::string &label,
                              const std::string &value, std::function<void()> onActivate);
    void addFocus(lv_obj_t *obj, FKind kind, std::function<void()> on_ok,
                  std::function<void(int)> on_adj = nullptr,
                  std::function<void()> on_edit = nullptr);
    void updateFocusEnabled(lv_obj_t *obj, bool enabled);
    void applyFocus();
    int focusIndexByObj(lv_obj_t *obj) const;
    void activateIndex(int idx);
    void adjustIndex(int idx, int dir);

    void buildShell();
    void buildPage();
    void buildWelcomePage(lv_obj_t *page);
    void buildDiskPage(lv_obj_t *page);
    void buildProbePage(lv_obj_t *page);
    void buildAndroidPage(lv_obj_t *page);
    void buildPersonalPage(lv_obj_t *page);
    void buildSizesPage(lv_obj_t *page);
    void buildConfirmPage(lv_obj_t *page);
    void buildInstallPage(lv_obj_t *page);
    void setPage(int page);
    void updateHeader();
    void updateNav();
    void setBusy(bool busy, const std::string &text = std::string());
    void resetInstallUi();
    void showDone();
    void showInstallError(int code, const std::string &message);
    void retryInstall();
    void showCancelConfirm();
    void doNext();
    void doBack();
    void moveRowFocus(int dir);
    void adjustPersonalRow(int dir);
    void startNumericEdit(int field);
    void confirmNumericEdit();
    void cancelNumericEdit();
    void numericInputText(const std::string &text);
    void numericBackspace();
    void numericClear();
    void numericRefreshLabel();
    void numRange(int *minv, int *maxv, const char **unit) const;
    int spinFieldByObj(lv_obj_t *o) const;
    void oskPoll();
    bool oskEnsureConnected();
    bool oskSend(const std::string &line);
    void oskShow(const char *mode);
    void oskHide();
    void oskClose();
    void oskHandleLine(const std::string &line);
    void updateOskLayout(bool active);
    std::string oskSocketPath() const;
    bool oskVisibleFileState() const;
    void refreshDiskSelection();
    void cycleDisk(int dir);
    void finishOverlay(int result);
    void closeOverlay();
    void doCancelInstall();
    void rebootNow();
    void checkRebootChild();
    void startInstall();

    std::string selectedTarget() const;
    bool reuseExisting() const;
    bool needsAndroidChoice() const;
    void selectAndroidMode(const std::string &mode);
    void confirmAndroidKeep();
    void refreshAndroidChoice();
    std::vector<std::string> androidArgs() const;
    std::string systemImageSlot() const;
    std::string systemImagePath() const;
    long long systemImageBytes() const;
    std::string systemImageSummary() const;
    bool targetUsable(const DiskInfo &d) const;
    std::string disabledReason(const DiskInfo &d) const;
    std::vector<std::string> personalArgs() const;
    std::vector<std::string> sizeArgs() const;
    void loadDisks();
    void probeTarget();
    void refreshPlan();
    void schedulePlan();

    void showOverlay(const std::string &title, const std::string &text,
                     const std::vector<std::string> &labels, int acceptIndex,
                     std::function<void(int)> onResult);
    void notify(const std::string &title, const std::string &text,
                std::function<void()> after = nullptr);
    void openChoice(const std::string &title, const std::vector<std::string> &options,
                    int current, std::function<void(int)> onPick);
    void startEdit(lv_obj_t *ta);
    void hideKeyboard();

    // UI state
    int m_winW = 1280, m_winH = 720;
    float m_scale = 1.0f;
    bool m_compact = false, m_tiny = false;
    lv_font_t *m_font_small = nullptr;
    lv_font_t *m_font_body = nullptr;
    lv_font_t *m_font_row = nullptr;
    lv_font_t *m_font_title = nullptr;
    lv_font_t *m_font_hero = nullptr;
    lv_obj_t *m_root = nullptr;
    lv_obj_t *m_step = nullptr;
    lv_obj_t *m_title = nullptr;
    lv_obj_t *m_sub = nullptr;
    lv_obj_t *m_line = nullptr;
    lv_obj_t *m_content = nullptr;
    lv_obj_t *m_busy_lbl = nullptr;
    lv_obj_t *m_backBtn = nullptr;
    lv_obj_t *m_backLbl = nullptr;
    lv_obj_t *m_nextBtn = nullptr;
    lv_obj_t *m_nextLbl = nullptr;
    int m_content_full_h = 0;
    int m_content_y = 0;
    lv_obj_t *m_overlay = nullptr;
    lv_obj_t *m_overlayCard = nullptr;
    lv_obj_t *m_edit_ta = nullptr;
    int m_edit_maxlen = 0;

    // page widgets / state
    int m_page = PageWelcome;
    std::vector<FocusItem> m_focus;
    int m_focus_idx = 0;
    std::vector<FocusItem> m_saved_focus;
    int m_saved_focus_idx = 0;
    bool m_overlay_open = false;
    bool m_overlay_choice = false;
    PadFamily m_padFamily = PadFamily::Xbox;

    std::vector<DiskInfo> m_disks;
    int m_selected = -1;
    Json m_probe;
    Json m_plan;
    std::string m_serial;
    bool m_planOk = false;
    bool m_plan_pending = false;
    uint32_t m_plan_due = 0;
    bool m_busy = false;
    bool m_installing = false;
    bool m_done = false;
    bool m_errorShown = false;
    bool m_retryPending = false;
    uint64_t m_install_gen = 0;
    pid_t m_reboot_pid = -1;
    std::string m_backup;
    std::string m_lastError;
    int m_lastErrorCode = 0;
    std::string m_log_text;

    // personal choices
    int m_locale_idx = 0;
    std::vector<std::string> m_tz_values;
    std::vector<std::string> m_tz_labels;
    int m_tz_idx = 0;
    std::vector<std::string> m_session_values;
    std::vector<std::string> m_session_labels;
    int m_session_idx = 0;
    std::string m_hostname;
    bool m_autologin = true;
    bool m_copyHome = false;
    bool m_cloneOverlay = false;
    lv_obj_t *m_locale_lbl = nullptr;
    lv_obj_t *m_tz_lbl = nullptr;
    lv_obj_t *m_session_lbl = nullptr;
    lv_obj_t *m_hostname_ta = nullptr;
    lv_obj_t *m_auto_lbl = nullptr;
    lv_obj_t *m_copy_home_lbl = nullptr;
    lv_obj_t *m_clone_overlay_lbl = nullptr;
    lv_obj_t *m_confirm_ta = nullptr;
    lv_obj_t *m_confirm_hint = nullptr;
    std::string m_confirm_text;

    // sizes (fixed layout: ESP + ARMDECK btrfs containing system and data)
    int m_esp = 512, m_data = 16;
    int m_min_esp = 128, m_min_data = 4;
    lv_obj_t *m_esp_lbl = nullptr;
    lv_obj_t *m_data_lbl = nullptr;
    lv_obj_t *m_size_info = nullptr;
    lv_obj_t *m_part_box = nullptr;

    // numeric input via the system on-screen keyboard
    bool m_num_open = false;
    int m_num_field = 0;
    bool m_num_fresh = false;
    std::string m_num_text;

    // system OSK (armdeck-osk) socket client
    int m_osk_fd = -1;
    bool m_osk_attached = false;
    bool m_osk_visible = false;
    std::string m_osk_buf;
    std::string m_osk_mode; /* "", "alpha", "numeric" */
    uint32_t m_osk_retry_ms = 0;

    // probe
    lv_obj_t *m_probe_summary = nullptr;
    lv_obj_t *m_probe_warn = nullptr;

    // Android data handling (when reuse_existing=false and android.present=true)
    std::string m_androidMode; /* "", "wipe", "keep" */
    lv_obj_t *m_android_wipe_row = nullptr;
    lv_obj_t *m_android_keep_row = nullptr;
    lv_obj_t *m_android_wipe_dot = nullptr;
    lv_obj_t *m_android_keep_dot = nullptr;
    lv_obj_t *m_android_next_row = nullptr;

    // disk
    lv_obj_t *m_disk_card_lbl = nullptr;
    lv_obj_t *m_welcome_pad_lbl = nullptr;
    lv_obj_t *m_welcome_page = nullptr;
    bool m_pad_present = false;
    std::string m_pad_name;
    lv_obj_t *m_disk_hint_lbl = nullptr;

    // install
    lv_obj_t *m_progress = nullptr;
    lv_obj_t *m_progress_fill = nullptr;
    lv_obj_t *m_progress_lbl = nullptr;
    lv_obj_t *m_install_step = nullptr;
    lv_obj_t *m_log = nullptr;
    lv_obj_t *m_cancel_btn = nullptr;
    lv_obj_t *m_install_panel = nullptr;
    lv_obj_t *m_done_panel = nullptr;
    lv_obj_t *m_done_lbl = nullptr;
    int m_progress_val = 0;

    // overlay
    std::function<void(int)> m_overlay_result;
    std::function<void()> m_quit;
    std::vector<std::function<void()>> m_pending;
    std::vector<lv_obj_t *> m_disk_cards;

    InstallerCli m_cli;
};
