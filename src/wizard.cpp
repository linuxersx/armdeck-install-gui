// SPDX-License-Identifier: GPL-3.0-or-later
#include "wizard.h"
#include <lvgl/font/lv_text.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <fcntl.h>
#include <csignal>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
static const uint32_t C_BG = 0x0f1117;
static const uint32_t C_PANEL = 0x171a24;
static const uint32_t C_CARD = 0x232839;
static const uint32_t C_BORDER = 0x2a2f3d;
static const uint32_t C_BORDER2 = 0x343b4f;
static const uint32_t C_TEXT = 0xe8eaf2;
static const uint32_t C_TEXT2 = 0x9aa2b8;
static const uint32_t C_TEXT3 = 0x7f879c;
static const uint32_t C_ACCENT = 0x4a8cff;
static const uint32_t C_ACCENT_BG = 0x2d4a7a;
static const uint32_t C_DANGER = 0xff6b6b;
static const uint32_t C_WARN = 0xf2c94c;

struct SimpleCb { std::function<void()> fn; };
static void simple_cb_event(lv_event_t *e) {
    SimpleCb *c = (SimpleCb *)lv_event_get_user_data(e);
    if (lv_event_get_code(e) == LV_EVENT_CLICKED && c && c->fn) c->fn();
}
static void simple_cb_delete(lv_event_t *e) {
    SimpleCb *c = (SimpleCb *)lv_event_get_user_data(e);
    if (lv_event_get_code(e) == LV_EVENT_DELETE) delete c;
}

static std::string humanBytes(long long bytes)
{
    if (bytes <= 0) return "-";
    double g = (double)bytes / (1024.0 * 1024.0 * 1024.0);
    char buf[64];
    if (g >= 1.0) {
        snprintf(buf, sizeof(buf), "%.*f GiB", g >= 10 ? 0 : 1, g);
    } else {
        snprintf(buf, sizeof(buf), "%.0f MiB", (double)bytes / (1024.0 * 1024.0));
    }
    return buf;
}

static bool fileExists(const std::string &p)
{
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

static std::string stepText(const std::string &id)
{
    if (id == "write-test") return "写入测试";
    if (id == "partition") return "创建分区";
    if (id == "format") return "格式化新分区";
    if (id == "copy-system") return "复制系统镜像";
    if (id == "customize") return "写入个性化配置";
    if (id == "verify") return "校验安装结果";
    if (id == "clone-overlay") return "复制 overlay";
    if (id == "copy-home") return "复制 home";
    if (id == "seed-home") return "初始化 home";
    if (id == "android-wipe") return "处理 Android 数据";
    return id;
}

static std::string trimCopy(const std::string &s)
{
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char)s[a])) a++;
    while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}

static std::string slotFromSystemImagePath(const std::string &pathIn)
{
    std::string path = trimCopy(pathIn);
    size_t slash = path.find_last_of('/');
    std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    if (base.size() >= 2 && base[base.size() - 2] == '.') {
        char c = (char)std::toupper((unsigned char)base.back());
        if (c == 'A' || c == 'B') return std::string(1, c);
    }
    return "";
}

static std::string partitionTypeLabel(const Json &p)
{
    std::string name = trimCopy(p.str("name"));
    std::string type = trimCopy(p.str("type"));
    /* The new armdeck-install shrinks userdata in place and keeps its original
     * GPT type/GUID.  Plan JSON may still carry the old 0700 value, or later
     * "keep"/"preserve"; never present that as a real partition type. */
    if (name == "userdata") return "保留原类型";
    if (type.empty()) return "未指定";
    if (type == "keep" || type == "preserve") return "保留原类型";
    return type;
}

static std::string jsonText(const Json &v)
{
    if (v.type == Json::String) return v.s;
    if (v.type == Json::Array) {
        std::string out;
        for (const Json &it : v.items()) {
            if (it.type != Json::String) continue;
            if (!out.empty()) out += ", ";
            out += it.s;
        }
        return out;
    }
    return "";
}

static bool validHostname(const std::string &s)
{
    if (s.empty() || s.size() > 63) return false;
    for (size_t i = 0; i < s.size(); i++) {
        unsigned char c = (unsigned char)s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-';
        if (!ok) return false;
        if ((i == 0 || i + 1 == s.size()) && c == '-') return false;
    }
    return true;
}

static bool isZoneinfo(const std::string &tz)
{
    if (tz.empty() || tz.find("..") != std::string::npos || tz[0] == '/') return false;
    return fileExists("/usr/share/zoneinfo/" + tz);
}

static void loadTimezoneList(std::vector<std::string> &values,
                             std::vector<std::string> &labels)
{
    values.clear(); labels.clear();
    values.push_back(""); labels.push_back("保持镜像默认");
    std::ifstream f("/usr/share/zoneinfo/zone.tab");
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> cols;
        size_t start = 0;
        while (start <= line.size()) {
            size_t tab = line.find('\t', start);
            cols.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
            if (tab == std::string::npos) break;
            start = tab + 1;
        }
        if (cols.size() < 3 || cols[2].empty()) continue;
        std::string tz = cols[2];
        std::string label = tz;
        if (cols.size() >= 4 && !cols[3].empty()) label += "  |  " + cols[3];
        values.push_back(tz);
        labels.push_back(label);
    }
    if (values.size() <= 1) {
        const char *zones[] = {"Asia/Shanghai", "Asia/Tokyo", "UTC", "Europe/London", "America/New_York"};
        for (const char *z : zones) { values.push_back(z); labels.push_back(z); }
    }
}

static std::string desktopValue(const std::string &path, const char *key)
{
    std::ifstream f(path);
    std::string line;
    std::string prefix = std::string(key) + "=";
    std::string fallback;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.rfind(prefix, 0) == 0) return line.substr(prefix.size());
        size_t b = line.find_first_not_of(" \t");
        if (b != std::string::npos && b > 0) line.erase(0, b);
        if (line.rfind(prefix, 0) == 0) return line.substr(prefix.size());
        std::string fb = std::string(key) + "[zh_CN]=";
        if (fallback.empty() && line.rfind(fb, 0) == 0) fallback = line.substr(fb.size());
    }
    return fallback;
}

static void loadSessionList(std::vector<std::string> &values, std::vector<std::string> &labels)
{
    values.clear(); labels.clear();
    values.push_back(""); labels.push_back("保持镜像默认");
    DIR *d = opendir("/usr/share/wayland-sessions");
    std::vector<std::string> files;
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != nullptr) {
            std::string n = ent->d_name;
            if (n.size() > 8 && n.substr(n.size() - 8) == ".desktop") files.push_back(n);
        }
        closedir(d);
    }
    std::sort(files.begin(), files.end());
    for (const std::string &f : files) {
        std::string path = "/usr/share/wayland-sessions/" + f;
        std::string name = desktopValue(path, "Name");
        if (name.empty()) name = f;
        values.push_back(f);
        labels.push_back(name + "  (" + f + ")");
    }
}

} // namespace

Wizard::Wizard(int width, int height, lv_font_t *font_small, lv_font_t *font_body,
               lv_font_t *font_row, lv_font_t *font_title, lv_font_t *font_hero)
    : m_winW(width), m_winH(height), m_font_small(font_small),
      m_font_body(font_body), m_font_row(font_row), m_font_title(font_title),
      m_font_hero(font_hero ? font_hero : font_title)
{
    {
        float sx = (float)m_winW / 800.0f;
        float sy = (float)m_winH / 720.0f;
        m_scale = sx < sy ? sx : sy;
        if (m_scale < 0.60f) m_scale = 0.60f;
        if (m_scale > 2.4f) m_scale = 2.4f;
    }
    m_compact = m_winW < 1000 || m_winH < 560;
    m_tiny = m_winW < 720 || m_winH < 460;
    loadTimezoneList(m_tz_values, m_tz_labels);
    loadSessionList(m_session_values, m_session_labels);

    m_cli.setCallbacks(
        [this](const Json &o) {
            std::string ev = o.str("event");
            if (ev == "step") {
                std::string id = o.str("id");
                std::string st = o.str("state");
                if (m_install_step) {
                    std::string txt = std::string(st == "start" ? "正在进行：" : "已完成：") + stepText(id);
                    lv_label_set_text(m_install_step, txt.c_str());
                }
                if (id == "write-test" && st == "start") m_progress_val = std::max(m_progress_val, 5);
                else if (id == "partition" && st == "done") m_progress_val = std::max(m_progress_val, 20);
                else if (id == "format" && st == "done") m_progress_val = std::max(m_progress_val, 30);
                else if (id == "customize" && st == "start") m_progress_val = std::max(m_progress_val, 84);
                else if (id == "verify" && st == "done") m_progress_val = std::max(m_progress_val, 90);
                if (m_progress_fill && m_progress) {
                    int tw = lv_obj_get_width(m_progress);
                    lv_obj_set_width(m_progress_fill, tw * m_progress_val / 100);
                    if (m_progress_lbl) {
                        char b[32]; snprintf(b, sizeof(b), "%d%%", m_progress_val);
                        lv_label_set_text(m_progress_lbl, b);
                    }
                }
            } else if (ev == "progress") {
                int pct = (int)o.integer("percent");
                m_progress_val = 30 + (int)(pct * 0.50);
                if (m_progress_fill && m_progress) {
                    int tw = lv_obj_get_width(m_progress);
                    lv_obj_set_width(m_progress_fill, tw * m_progress_val / 100);
                    if (m_progress_lbl) {
                        char b[32]; snprintf(b, sizeof(b), "%d%%", m_progress_val);
                        lv_label_set_text(m_progress_lbl, b);
                    }
                }
            } else if (ev == "backup") {
                m_backup = o.str("path");
            } else if (ev == "customize") {
                std::string line = "个性化：语言=" + o.str("locale") + " 时区=" + o.str("timezone") +
                    " 会话=" + o.str("session") + " 主机名=" + o.str("hostname") +
                    " 自动登录=" + o.str("autologin");
                if (m_log) {
                    m_log_text += line + "\n";
                    if (m_log_text.size() > 28000) m_log_text.erase(0, m_log_text.size() - 28000);
                    lv_textarea_set_text(m_log, m_log_text.c_str());
                    lv_textarea_set_cursor_pos(m_log, LV_TEXTAREA_CURSOR_LAST);
                }
            } else if (ev == "done") {
                m_backup = o.str("backup");
                showDone();
            } else if (ev == "error") {
                showInstallError((int)o.integer("code"), o.str("message"));
            }
        },
        [this](const std::string &line) {
            if (!m_log) return;
            m_log_text += line + "\n";
            if (m_log_text.size() > 28000) m_log_text.erase(0, m_log_text.size() - 28000);
            lv_textarea_set_text(m_log, m_log_text.c_str());
            lv_textarea_set_cursor_pos(m_log, LV_TEXTAREA_CURSOR_LAST);
        },
        [this](int code, bool cancelled, uint64_t generation) {
            if (generation != m_install_gen) return;
            m_installing = false;
            if (m_done) return;
            if (cancelled) {
                m_retryPending = false;
                if (m_overlay_open) closeOverlay();
                m_lastError = "安装已取消";
                m_lastErrorCode = 0;
                if (m_install_step) lv_label_set_text(m_install_step, m_lastError.c_str());
                setPage(PageConfirm);
                notify("安装已取消", "安装器已终止，临时挂载由安装器清理。\n需要继续时请重新输入 serial 开始安装。");
                return;
            }
            if (m_retryPending) {
                m_retryPending = false;
                retryInstall();
                return;
            }
            if (code != 0) {
                if (m_errorShown && m_lastErrorCode == code) return;
                std::string msg;
                switch (code) {
                    case 2: msg = "参数错误（GUI 逻辑问题）"; break;
                    case 3: msg = "预检失败：目标盘、工具或空间不满足"; break;
                    case 4: msg = "确认失败：确认串不匹配"; break;
                    case 5: msg = "写入失败，可尝试 --resume 继续"; break;
                    case 6: msg = "校验失败，建议重新安装"; break;
                    default: msg = "安装器退出码 " + std::to_string(code); break;
                }
                if (!m_lastError.empty() && m_lastErrorCode == code) msg = m_lastError;
                showInstallError(code, msg);
            }
        });
}

Wizard::~Wizard()
{
    m_cli.setCallbacks(nullptr, nullptr, nullptr);
    if (m_cli.installRunning()) m_cli.cancelInstall();
    m_cli.stopAndWait(1500);
    if (m_reboot_pid > 0) {
        int st = 0;
        waitpid(m_reboot_pid, &st, WNOHANG);
        m_reboot_pid = -1;
    }
    if (m_osk_visible || m_osk_fd >= 0) oskHide();
    oskClose();
    if (m_overlay && lv_obj_is_valid(m_overlay)) lv_obj_del(m_overlay);
}

int Wizard::px(int v) const
{
    int r = (int)((float)v * m_scale + 0.5f);
    return std::max(2, r);
}

int Wizard::textW(lv_font_t *font, const std::string &text) const
{
    if (!font) return 0;
    lv_point_t sz;
    lv_text_get_size(&sz, text.c_str(), font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return (int)sz.x;
}

lv_obj_t *Wizard::mk_obj(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

lv_obj_t *Wizard::mk_label(lv_obj_t *parent, const std::string &text, lv_font_t *font,
                           uint32_t color, bool wrap)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_remove_style_all(l);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_line_space(l, px(6), 0);
    lv_label_set_text(l, text.c_str());
    if (wrap) {
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, lv_pct(100));
        lv_obj_set_height(l, LV_SIZE_CONTENT);
    }
    return l;
}

lv_obj_t *Wizard::mk_panel(lv_obj_t *parent)
{
    lv_obj_t *p = mk_obj(parent);
    lv_obj_set_style_bg_color(p, lv_color_hex(C_PANEL), 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(p, 1, 0);
    lv_obj_set_style_border_color(p, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_radius(p, px(10), 0);
    lv_obj_set_style_pad_all(p, px(14), 0);
    return p;
}

static void focus_click_cb(lv_event_t *e);
static void focus_value_changed_cb(lv_event_t *e);

lv_obj_t *Wizard::mk_button(lv_obj_t *parent, const std::string &text,
                            std::function<void()> cb, bool primary, int width)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_style_bg_color(b, lv_color_hex(primary ? C_ACCENT_BG : C_CARD), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(primary ? C_ACCENT : C_BORDER2), 0);
    lv_obj_set_style_radius(b, px(10), 0);
    lv_obj_set_style_pad_hor(b, px(18), 0);
    lv_obj_set_height(b, px(50));
    if (width > 0) {
        int need = textW(m_font_body, text) + px(40);
        lv_obj_set_width(b, std::max(width, need));
    } else {
        lv_obj_set_width(b, lv_pct(100));
    }
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_remove_style_all(l);
    lv_obj_set_style_text_font(l, m_font_body, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(C_TEXT), 0);
    lv_label_set_text(l, text.c_str());
    lv_obj_center(l);
    lv_obj_set_user_data(b, this);
    lv_obj_add_event_cb(b, focus_click_cb, LV_EVENT_CLICKED, this);
    addFocus(b, FKind::Button, std::move(cb));
    return b;
}

lv_obj_t *Wizard::mk_scroll_page()
{
    lv_obj_t *page = mk_obj(m_content);
    lv_obj_set_pos(page, 0, 0);
    lv_obj_set_size(page, lv_pct(100), lv_pct(100));
    lv_obj_set_style_pad_all(page, 0, 0);
    lv_obj_set_style_pad_row(page, px(10), 0);
    lv_obj_set_layout(page, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(page, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(page, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(page, LV_DIR_VER);
    lv_obj_add_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(page, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_width(page, px(5), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(page, lv_color_hex(C_ACCENT), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(page, 160, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(page, LV_RADIUS_CIRCLE, LV_PART_SCROLLBAR);
    return page;
}

lv_obj_t *Wizard::mk_row(lv_obj_t *parent)
{
    lv_obj_t *r = mk_obj(parent);
    lv_obj_set_width(r, lv_pct(100));
    lv_obj_set_style_bg_color(r, lv_color_hex(C_PANEL), 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_style_border_color(r, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_radius(r, px(10), 0);
    lv_obj_set_style_pad_hor(r, px(14), 0);
    lv_obj_set_style_pad_ver(r, px(8), 0);
    lv_obj_set_height(r, px(54));
    return r;
}

void Wizard::addFocus(lv_obj_t *obj, FKind kind, std::function<void()> on_ok,
                      std::function<void(int)> on_adj, std::function<void()> on_edit)
{
    FocusItem it;
    it.obj = obj;
    it.kind = kind;
    it.on_ok = std::move(on_ok);
    it.on_adj = std::move(on_adj);
    it.on_edit = std::move(on_edit);
    m_focus.push_back(it);
    lv_obj_set_user_data(obj, this);
}

static void focus_click_cb(lv_event_t *e)
{
    lv_obj_t *obj = (lv_obj_t *)lv_event_get_target(e);
    Wizard *w = (Wizard *)lv_event_get_user_data(e);
    if (w && obj) w->clickObject(obj);
}

void Wizard::clickObject(lv_obj_t *obj)
{
    int idx = focusIndexByObj(obj);
    if (idx < 0) return;
    m_focus_idx = idx;
    applyFocus();
    if (!m_focus[idx].enabled) return;
    std::function<void()> cb = m_focus[idx].on_ok;
    if (cb) m_pending.push_back(std::move(cb));
}

int Wizard::focusIndexByObj(lv_obj_t *obj) const
{
    for (size_t i = 0; i < m_focus.size(); i++)
        if (m_focus[i].obj == obj) return (int)i;
    return -1;
}

void Wizard::activateIndex(int idx)
{
    if (idx < 0 || idx >= (int)m_focus.size()) return;
    m_focus_idx = idx;
    if (!m_focus[idx].enabled) return;
    /* Copy before invoking: the callback may rebuild m_focus or close an
     * overlay that owns this std::function. */
    std::function<void()> cb = m_focus[idx].on_ok;
    if (cb) cb();
}

void Wizard::adjustIndex(int idx, int dir)
{
    if (idx < 0 || idx >= (int)m_focus.size()) return;
    if (!m_focus[idx].enabled) return;
    std::function<void(int)> cb = m_focus[idx].on_adj;
    if (cb) cb(dir);
}

void Wizard::updateFocusEnabled(lv_obj_t *obj, bool enabled)
{
    int idx = focusIndexByObj(obj);
    if (idx < 0) return;
    m_focus[idx].enabled = enabled;
    if (!obj || !lv_obj_is_valid(obj)) return;
    lv_obj_set_style_opa(obj, enabled ? LV_OPA_COVER : LV_OPA_40, 0);
    if (enabled) lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    else lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
}

void Wizard::applyFocus()
{
    bool overlay = m_overlay_open;
    bool rowsPage = !overlay && (m_page == PagePersonal || m_page == PageSizes ||
                                  m_page == PageConfirm || m_page == PageAndroid);
    for (size_t i = 0; i < m_focus.size(); i++) {
        lv_obj_t *o = m_focus[i].obj;
        if (!o || !lv_obj_is_valid(o)) continue;
        bool on = (int)i == m_focus_idx && m_focus[i].enabled;
        lv_obj_set_style_outline_width(o, 0, 0);
        if (overlay) {
            if (m_focus[i].kind == FKind::Button) {
                lv_obj_set_style_bg_color(o, lv_color_hex(on ? C_ACCENT_BG : C_CARD), 0);
                lv_obj_set_style_border_color(o, lv_color_hex(on ? C_ACCENT : C_BORDER2), 0);
                lv_obj_set_style_border_width(o, on ? 2 : 1, 0);
            }
        } else if (rowsPage) {
            bool isRow = m_focus[i].kind == FKind::Row || m_focus[i].kind == FKind::Spin ||
                         m_focus[i].kind == FKind::Text;
            if (isRow) {
                lv_obj_set_style_bg_color(o, lv_color_hex(on ? C_ACCENT_BG : C_PANEL), 0);
                lv_obj_set_style_border_color(o, lv_color_hex(on ? C_ACCENT : C_BORDER), 0);
                lv_obj_set_style_border_width(o, on ? 2 : 1, 0);
                lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
            } else if (m_focus[i].kind == FKind::Button) {
                lv_obj_set_style_bg_color(o, lv_color_hex(on ? C_ACCENT_BG : C_CARD), 0);
                lv_obj_set_style_border_color(o, lv_color_hex(on ? C_ACCENT : C_BORDER2), 0);
                lv_obj_set_style_border_width(o, on ? 2 : 1, 0);
            }
        } else {
            if (o == m_backBtn) {
                lv_obj_set_style_bg_color(o, lv_color_hex(C_CARD), 0);
                lv_obj_set_style_border_color(o, lv_color_hex(C_BORDER2), 0);
                lv_obj_set_style_border_width(o, 1, 0);
            } else if (o == m_nextBtn) {
                lv_obj_set_style_bg_color(o, lv_color_hex(C_ACCENT_BG), 0);
                lv_obj_set_style_border_color(o, lv_color_hex(C_ACCENT), 0);
                lv_obj_set_style_border_width(o, 1, 0);
            }
        }
        if (on && (overlay || rowsPage)) lv_obj_scroll_to_view(o, LV_ANIM_OFF);
    }
}

lv_obj_t *Wizard::mk_spin_row(lv_obj_t *parent, const std::string &label,
                              int *value, int minv, int maxv, const char *unit,
                              std::function<void()> onChange)
{
    lv_obj_t *row = mk_row(parent);
    lv_obj_t *lbl = mk_label(row, label, m_font_body, C_TEXT, false);
    lv_obj_set_pos(lbl, px(10), px(10));
    lv_obj_set_size(lbl, lv_pct(68), px(34));
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_t *val = mk_label(row, "", m_font_body, C_TEXT, false);
    lv_obj_align(val, LV_ALIGN_RIGHT_MID, -px(78), 0);
    lv_obj_set_width(val, px(150));
    lv_obj_set_style_text_align(val, LV_TEXT_ALIGN_RIGHT, 0);
    auto update = [val, value, unit]() {
        char b[64];
        snprintf(b, sizeof(b), "%d %s", *value, unit ? unit : "");
        if (val && lv_obj_is_valid(val)) lv_label_set_text(val, b);
    };
    update();
    lv_obj_t *minus = mk_obj(row);
    lv_obj_set_style_bg_color(minus, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(minus, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(minus, px(8), 0);
    lv_obj_set_style_border_width(minus, 1, 0);
    lv_obj_set_style_border_color(minus, lv_color_hex(C_BORDER2), 0);
    lv_obj_set_size(minus, px(34), px(34));
    lv_obj_align(minus, LV_ALIGN_RIGHT_MID, -px(34), 0);
    lv_obj_add_flag(minus, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *ml = mk_label(minus, "-", m_font_body, C_TEXT, false);
    lv_obj_center(ml);
    lv_obj_t *plus = mk_obj(row);
    lv_obj_set_style_bg_color(plus, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(plus, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(plus, px(8), 0);
    lv_obj_set_style_border_width(plus, 1, 0);
    lv_obj_set_style_border_color(plus, lv_color_hex(C_BORDER2), 0);
    lv_obj_set_size(plus, px(34), px(34));
    lv_obj_align(plus, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_flag(plus, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *pl = mk_label(plus, "+", m_font_body, C_TEXT, false);
    lv_obj_center(pl);
    auto adjust = [this, row, value, minv, maxv, onChange, update](int dir) {
        int nv = *value + dir;
        if (nv < minv) nv = minv;
        if (nv > maxv) nv = maxv;
        if (nv == *value) return;
        *value = nv;
        update();
        int idx = focusIndexByObj(row);
        if (idx >= 0) { m_focus_idx = idx; applyFocus(); }
        if (onChange) onChange();
    };
    SimpleCb *mcb = new SimpleCb{[adjust]() { adjust(-1); }};
    lv_obj_add_event_cb(minus, simple_cb_event, LV_EVENT_CLICKED, mcb);
    lv_obj_add_event_cb(minus, simple_cb_delete, LV_EVENT_DELETE, mcb);
    SimpleCb *pcb = new SimpleCb{[adjust]() { adjust(1); }};
    lv_obj_add_event_cb(plus, simple_cb_event, LV_EVENT_CLICKED, pcb);
    lv_obj_add_event_cb(plus, simple_cb_delete, LV_EVENT_DELETE, pcb);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, focus_click_cb, LV_EVENT_CLICKED, this);
    addFocus(row, FKind::Spin, nullptr, [adjust](int d) { adjust(d); });
    return val;
}

lv_obj_t *Wizard::mk_text_area(lv_obj_t *parent, const std::string &placeholder,
                               const std::string &text, int maxlen)
{
    lv_obj_t *ta = lv_textarea_create(parent);
    lv_obj_remove_style_all(ta);
    lv_obj_set_width(ta, lv_pct(100));
    lv_obj_set_height(ta, px(50));
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_max_length(ta, maxlen);
    lv_textarea_set_placeholder_text(ta, placeholder.c_str());
    lv_textarea_set_text(ta, text.c_str());
    lv_obj_set_style_bg_color(ta, lv_color_hex(C_PANEL), 0);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(C_BORDER2), 0);
    lv_obj_set_style_radius(ta, px(10), 0);
    lv_obj_set_style_pad_hor(ta, px(12), 0);
    lv_obj_set_style_pad_ver(ta, px(8), 0);
    lv_obj_set_style_text_font(ta, m_font_body, 0);
    lv_obj_set_style_text_color(ta, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_text_color(ta, lv_color_hex(C_TEXT3), LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_border_color(ta, lv_color_hex(C_ACCENT), LV_STATE_FOCUSED);
    lv_obj_set_user_data(ta, this);
    lv_obj_add_event_cb(ta, focus_click_cb, LV_EVENT_CLICKED, this);
    lv_obj_add_event_cb(ta, focus_value_changed_cb, LV_EVENT_VALUE_CHANGED, this);
    addFocus(ta, FKind::Text,
             [this, ta]() { startEdit(ta); },
             nullptr,
             [this, ta, maxlen]() { m_edit_maxlen = maxlen; startEdit(ta); });
    return ta;
}

void Wizard::textChangedObject(lv_obj_t *obj)
{
    const char *t = lv_textarea_get_text(obj);
    std::string s = t ? t : "";
    if (obj == m_hostname_ta) m_hostname = s;
    else if (obj == m_confirm_ta) {
        m_confirm_text = s;
        if (m_confirm_hint) lv_label_set_text(m_confirm_hint, "提示：也可输入 ERASE");
    }
    updateNav();
}

void Wizard::editObject(lv_obj_t *obj)
{
    startEdit(obj);
}

static void focus_value_changed_cb(lv_event_t *e)
{
    lv_obj_t *obj = (lv_obj_t *)lv_event_get_target(e);
    Wizard *w = (Wizard *)lv_event_get_user_data(e);
    if (w && obj) w->textChangedObject(obj);
}

lv_obj_t *Wizard::mk_selector_row(lv_obj_t *parent, const std::string &label,
                                  const std::string &value, std::function<void()> onActivate)
{
    lv_obj_t *row = mk_row(parent);
    lv_obj_t *lbl = mk_label(row, label, m_font_body, C_TEXT, false);
    lv_obj_set_pos(lbl, px(10), px(11));
    lv_obj_set_size(lbl, lv_pct(62), px(32));
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_t *val = mk_label(row, value + "  >", m_font_small, C_TEXT2, false);
    lv_obj_align(val, LV_ALIGN_RIGHT_MID, -px(8), 0);
    lv_obj_set_width(val, px(330));
    lv_obj_set_style_text_align(val, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(val, LV_LABEL_LONG_DOT);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, focus_click_cb, LV_EVENT_CLICKED, this);
    addFocus(row, FKind::Row, std::move(onActivate));
    return val;
}

void Wizard::startEdit(lv_obj_t *ta)
{
    if (!ta || !lv_obj_is_valid(ta)) return;
    m_edit_ta = ta;
    m_osk_mode = "alpha";
    m_osk_retry_ms = lv_tick_get() + 120;
    lv_obj_add_state(ta, LV_STATE_FOCUSED);
    updateOskLayout(true);
    oskShow("alpha");
}

void Wizard::hideKeyboard()
{
    if (m_edit_ta && lv_obj_is_valid(m_edit_ta))
        lv_obj_remove_state(m_edit_ta, LV_STATE_FOCUSED);
    m_edit_ta = nullptr;
    if (!m_num_open) {
        m_osk_mode.clear();
        updateOskLayout(false);
        oskHide();
    }
}

void Wizard::textInput(const char *text)
{
    if (!text || !*text) return;
    if (m_overlay_open) return;
    if (m_num_open) {
        numericInputText(text);
        return;
    }
    if (!m_edit_ta && m_focus_idx >= 0 && m_focus_idx < (int)m_focus.size() &&
        m_focus[m_focus_idx].kind == FKind::Text && m_focus[m_focus_idx].enabled)
        startEdit(m_focus[m_focus_idx].obj);
    lv_obj_t *ta = m_edit_ta;
    if (!ta || !lv_obj_is_valid(ta)) return;
    size_t cur = strlen(lv_textarea_get_text(ta));
    size_t add = strlen(text);
    if (m_edit_maxlen > 0 && cur + add > (size_t)m_edit_maxlen) {
        add = (size_t)m_edit_maxlen > cur ? (size_t)m_edit_maxlen - cur : 0;
    }
    if (add == 0) return;
    std::string part(text, add);
    lv_textarea_add_text(ta, part.c_str());
    textChangedObject(ta);
}

void Wizard::build()
{
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(scr, m_font_body, 0);
    lv_obj_set_style_text_color(scr, lv_color_hex(C_TEXT), 0);
    m_root = mk_obj(scr);
    lv_obj_set_pos(m_root, 0, 0);
    lv_obj_set_size(m_root, m_winW, m_winH);

    int mx = m_tiny ? 8 : px(36);
    int my = m_tiny ? 6 : px(28);
    int gap = m_tiny ? px(6) : px(12);

    m_step = mk_label(m_root, "第 1 / 6 步", m_font_small, C_TEXT3, false);
    lv_obj_set_pos(m_step, mx, my);

    int title_h = lv_font_get_line_height(m_font_title);
    m_title = mk_label(m_root, "", m_font_title, C_TEXT, false);
    lv_obj_set_pos(m_title, mx, my + lv_font_get_line_height(m_font_small) + px(2));
    lv_obj_set_size(m_title, m_winW - mx * 2, title_h + 4);

    int sub_y = my + lv_font_get_line_height(m_font_small) + px(2) + title_h + px(4);
    int sub_h = m_tiny ? 0 : lv_font_get_line_height(m_font_small) + 4;
    m_sub = mk_label(m_root, "", m_font_small, C_TEXT2, true);
    lv_obj_set_pos(m_sub, mx, sub_y);
    lv_obj_set_size(m_sub, m_winW - mx * 2, sub_h + 4);
    if (m_tiny) lv_obj_add_flag(m_sub, LV_OBJ_FLAG_HIDDEN);

    int line_y = sub_y + sub_h + px(8);
    m_line = mk_obj(m_root);
    lv_obj_set_pos(m_line, mx, line_y);
    lv_obj_set_size(m_line, m_winW - mx * 2, 1);
    lv_obj_set_style_bg_color(m_line, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_bg_opa(m_line, LV_OPA_COVER, 0);

    int content_y = line_y + 1 + gap;
    int footer_h = px(50);
    int footer_y = m_winH - (m_tiny ? 6 : px(24)) - footer_h;
    int content_h = footer_y - content_y - gap;
    if (content_h < px(80)) content_h = px(80);
    m_content = mk_obj(m_root);
    lv_obj_set_pos(m_content, mx, content_y);
    lv_obj_set_size(m_content, m_winW - mx * 2, content_h);
    m_content_y = content_y;
    m_content_full_h = content_h;

    m_busy_lbl = mk_label(m_root, "", m_font_small, C_ACCENT, false);
    lv_obj_set_pos(m_busy_lbl, mx, footer_y - px(26));
    lv_obj_set_width(m_busy_lbl, m_winW - mx * 2);
    lv_obj_set_style_text_align(m_busy_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_flag(m_busy_lbl, LV_OBJ_FLAG_HIDDEN);

    int bw = px(180);
    m_backBtn = mk_button(m_root, "返回  (B / Esc)", [this]() { doBack(); }, false, bw);
    lv_obj_set_pos(m_backBtn, mx, footer_y);
    m_backLbl = lv_obj_get_child(m_backBtn, 0);

    m_nextBtn = mk_button(m_root, "下一步  (A / Enter)", [this]() { doNext(); }, true, px(220));
    lv_obj_set_pos(m_nextBtn, m_winW - mx - px(220), footer_y);
    m_nextLbl = lv_obj_get_child(m_nextBtn, 0);

    setPage(PageWelcome);
    loadDisks();
}

void Wizard::setPage(int page)
{
    if (page < 0) page = 0;
    if (page >= PageCount) page = PageCount - 1;
    m_page = page;
    if (m_num_open) cancelNumericEdit();
    if (page == PageConfirm) m_confirm_text.clear();
    if (page == PageSizes) {
        m_planOk = false;
        schedulePlan();
    }
    hideKeyboard();
    buildPage();
    updateHeader();
    updateNav();
    if (page == PageInstall) resetInstallUi();
}

void Wizard::buildPage()
{
    if (!m_content) return;
    lv_obj_clean(m_content);
    m_pending.clear();
    m_focus.clear();
    m_focus_idx = 0;
    m_disk_card_lbl = m_disk_hint_lbl = nullptr;
    m_welcome_pad_lbl = nullptr;
    m_welcome_page = nullptr;
    m_disk_cards.clear();
    m_probe_summary = m_probe_warn = nullptr;
    m_android_wipe_row = m_android_keep_row = nullptr;
    m_android_wipe_dot = m_android_keep_dot = nullptr;
    m_android_next_row = nullptr;
    m_locale_lbl = m_tz_lbl = m_session_lbl = nullptr;
    m_hostname_ta = m_auto_lbl = nullptr;
    m_copy_home_lbl = m_clone_overlay_lbl = nullptr;
    m_esp_lbl = m_data_lbl = nullptr;
    m_size_info = m_part_box = nullptr;
    m_confirm_ta = m_confirm_hint = nullptr;
    m_progress = m_progress_fill = m_progress_lbl = nullptr;
    m_install_step = m_log = m_cancel_btn = nullptr;
    m_install_panel = m_done_panel = m_done_lbl = nullptr;

    lv_obj_t *pageObj = nullptr;
    if (m_page == PageInstall) {
        pageObj = mk_obj(m_content);
        lv_obj_set_pos(pageObj, 0, 0);
        lv_obj_set_size(pageObj, lv_pct(100), lv_pct(100));
        buildInstallPage(pageObj);
    } else {
        pageObj = mk_scroll_page();
        switch (m_page) {
            case PageWelcome: buildWelcomePage(pageObj); break;
            case PageDisk: buildDiskPage(pageObj); break;
            case PageProbe: buildProbePage(pageObj); break;
            case PageAndroid: buildAndroidPage(pageObj); break;
            case PagePersonal: buildPersonalPage(pageObj); break;
            case PageSizes: buildSizesPage(pageObj); break;
            case PageConfirm: buildConfirmPage(pageObj); break;
            default: break;
        }
    }
    // Footer buttons participate in focus on non-install pages.  On the
    // personalisation page "下一步" lives as the last list row instead.
    if (m_page != PageInstall) {
        addFocus(m_backBtn, FKind::Button, [this]() { doBack(); });
        if (m_page != PagePersonal && m_page != PageSizes && m_page != PageAndroid)
            addFocus(m_nextBtn, FKind::Button, [this]() { doNext(); });
    }
    // Default focus by page.
    if (m_page == PageConfirm && m_confirm_ta) {
        int idx = focusIndexByObj(m_confirm_ta);
        if (idx >= 0) m_focus_idx = idx;
    } else if (m_page == PageSizes && m_esp_lbl) {
        // focus first spin row: find it
        for (size_t i = 0; i < m_focus.size(); i++)
            if (m_focus[i].kind == FKind::Spin) { m_focus_idx = (int)i; break; }
    } else if (m_page == PageAndroid && !m_focus.empty()) {
        m_focus_idx = 0;
    } else if (m_page == PageInstall && m_cancel_btn) {
        int idx = focusIndexByObj(m_cancel_btn);
        if (idx >= 0) m_focus_idx = idx;
    } else if (m_page == PageWelcome || m_page == PageDisk || m_page == PageProbe) {
        int idx = focusIndexByObj(m_nextBtn);
        if (idx >= 0) m_focus_idx = idx;
    } else if (m_page == PagePersonal && !m_focus.empty()) {
        m_focus_idx = 0;
    }
    if (m_focus_idx >= (int)m_focus.size()) m_focus_idx = 0;
    applyFocus();
}

void Wizard::buildWelcomePage(lv_obj_t *page)
{
    m_welcome_page = page;
    lv_obj_set_flex_align(page, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(page, 0, 0);

    int margin = m_tiny ? 8 : px(36);
    int maxW = px(1400);
    int availW = m_winW - margin * 2;
    if (availW < px(200)) availW = px(200);
    int wrapW = std::min(availW, maxW);

    lv_obj_t *wrap = mk_obj(page);
    lv_obj_set_size(wrap, wrapW, LV_SIZE_CONTENT);
    lv_obj_set_layout(wrap, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(wrap, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(wrap, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(wrap, m_compact ? px(8) : px(16), 0);

    lv_obj_t *hero = mk_obj(wrap);
    lv_obj_set_width(hero, lv_pct(100));
    lv_obj_set_height(hero, LV_SIZE_CONTENT);
    lv_obj_set_layout(hero, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(hero, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(hero, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(hero, m_compact ? px(3) : px(5), 0);

    lv_obj_t *name = mk_label(hero, "太极", m_font_hero, C_TEXT, false);
    lv_obj_set_width(name, lv_pct(100));
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *en = mk_label(hero, "TAIJI / NOVARETRO DESKTOP", m_font_small, C_TEXT2, false);
    lv_obj_set_width(en, lv_pct(100));
    lv_obj_set_style_text_align(en, LV_TEXT_ALIGN_CENTER, 0);

    std::string padText = m_pad_present && !m_pad_name.empty()
        ? "已识别手柄：" + m_pad_name
        : std::string("未检测到手柄，可使用触摸或键盘操作");
    m_welcome_pad_lbl = mk_label(hero, padText, m_font_small, C_TEXT2, false);
    lv_obj_set_width(m_welcome_pad_lbl, lv_pct(100));
    lv_obj_set_style_text_align(m_welcome_pad_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(m_welcome_pad_lbl, LV_LABEL_LONG_DOT);

    lv_obj_t *start = mk_label(hero, "按 A 开始", m_font_body, C_ACCENT, false);
    lv_obj_set_width(start, lv_pct(100));
    lv_obj_set_style_text_align(start, LV_TEXT_ALIGN_CENTER, 0);

    bool stack = m_winW < 900 || (float)m_winW / (float)m_winH < 1.25f;
    lv_obj_t *cols = mk_obj(wrap);
    lv_obj_set_width(cols, lv_pct(100));
    lv_obj_set_height(cols, LV_SIZE_CONTENT);
    lv_obj_set_layout(cols, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(cols, stack ? LV_FLEX_FLOW_COLUMN : LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(cols, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    if (stack) lv_obj_set_style_pad_row(cols, m_compact ? px(8) : px(12), 0);
    else lv_obj_set_style_pad_column(cols, px(14), 0);

    auto makeCard = [&](const char *title, uint32_t titleColor) {
        lv_obj_t *card = mk_panel(cols);
        lv_obj_set_size(card, stack ? lv_pct(100) : lv_pct(49), LV_SIZE_CONTENT);
        lv_obj_set_layout(card, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        if (m_compact) lv_obj_set_style_pad_all(card, px(10), 0);
        lv_obj_set_style_pad_row(card, m_compact ? px(5) : px(8), 0);
        lv_obj_t *t = mk_label(card, title, m_font_row, titleColor, false);
        lv_obj_set_width(t, lv_pct(100));
        return card;
    };

    lv_obj_t *flow = makeCard("安装流程", C_TEXT);
    static const char *const flowLines[] = {
        "1. 选择内部存储目标盘",
        "2. 核对型号、容量与序列号",
        "3. 个性化设置（可全部保持默认）",
        "4. 调整分区大小（两分区：ESP + ARMDECK(btrfs)，默认 512M / 16G）",
        "5. 输入 serial 或 ERASE 确认",
        "6. 等待安装与校验完成",
    };
    for (const char *line : flowLines) {
        lv_obj_t *l = mk_label(flow, line, m_font_body, C_TEXT, true);
        lv_obj_set_width(l, lv_pct(100));
    }

    lv_obj_t *readme = makeCard("安装必读", C_WARN);
    static const char *const readmeLines[] = {
        "- 开始安装前只读取磁盘信息，不会写入或修改磁盘。",
        "- 安装会原地缩小 userdata 尾部空间（保留原 GPT 类型/GUID），并在其后新建 ESP + ARMDECK 分区。",
        "- /home、/var、/etc 的共享数据会保留；仍建议先备份重要数据。",
        "- 目标初始只写入 ARMDECKSYS.A，首次 OTA 更新后才会生成 B 槽；即使当前运行的是 B 槽，也会把 B 槽系统镜像复制到目标 A 槽。",
        "- 仅支持内置 eMMC / UFS / NVMe，需插入 ArmDeck SD 卡。",
        "- 安装过程中请勿断电、重启或拔出 SD 卡。",
        "- 个性化全部保持默认时，只写入 SDDM 自动登录配置，不修改 ARMDECKSYS。",
        "- 校验通过后重启，在启动菜单选择「内置」。",
    };
    for (const char *line : readmeLines) {
        lv_obj_t *l = mk_label(readme, line, m_font_body, C_TEXT, true);
        lv_obj_set_width(l, lv_pct(100));
    }

    lv_obj_update_layout(page);
    if (!stack) {
        int h1 = lv_obj_get_height(flow);
        int h2 = lv_obj_get_height(readme);
        int mh = std::max(h1, h2);
        if (mh > 0) {
            lv_obj_set_height(flow, mh);
            lv_obj_set_height(readme, mh);
        }
        lv_obj_update_layout(page);
    }
    int page_h = lv_obj_get_height(page);
    int wrap_h = lv_obj_get_height(wrap);
    if (wrap_h > 0 && page_h > 0 && wrap_h > page_h - px(4)) {
        lv_obj_set_flex_align(page, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    }
}

void Wizard::buildDiskPage(lv_obj_t *page)
{
    lv_obj_t *head = mk_obj(page);
    lv_obj_set_width(head, lv_pct(100));
    lv_obj_set_height(head, px(44));
    lv_obj_t *sec = mk_label(head, "检测到的内部存储", m_font_body, C_TEXT2, false);
    lv_obj_set_pos(sec, 0, px(8));
    mk_button(head, "刷新", [this]() { loadDisks(); }, false, px(140));
    lv_obj_t *refresh = lv_obj_get_child(head, 1);
    if (refresh) { lv_obj_align(refresh, LV_ALIGN_RIGHT_MID, 0, 0); lv_obj_set_height(refresh, px(40)); }

    m_disk_cards.clear();

    if (m_disks.empty()) {
        lv_obj_t *card = mk_panel(page);
        lv_obj_set_width(card, lv_pct(100));
        lv_obj_set_height(card, LV_SIZE_CONTENT);
        m_disk_card_lbl = mk_label(card, "没有找到内部存储。\n请连接带 userdata 的内部磁盘。",
                                   m_font_body, C_TEXT, true);
    } else {
        for (size_t i = 0; i < m_disks.size(); i++) {
            const DiskInfo &d = m_disks[i];
            bool usable = targetUsable(d);
            lv_obj_t *card = mk_panel(page);
            lv_obj_set_width(card, lv_pct(100));
            lv_obj_set_height(card, LV_SIZE_CONTENT);
            lv_obj_set_style_border_color(card, lv_color_hex(C_BORDER), 0);
            lv_obj_set_style_border_width(card, 1, 0);
            std::string label = (d.model.empty() ? d.path : d.model) + "  |  " +
                (d.bus.empty() ? "disk" : d.bus) + "  |  " + humanBytes(d.size) + "\n" +
                d.path + "  |  serial " + (d.serial.empty() ? "-" : d.serial);
            if (!usable) label += "\n不可选：" + disabledReason(d);
            else if (d.recommended) label += "\n推荐目标";
            else if ((int)i == m_selected) label += "\n已选择";
            lv_obj_t *lbl = mk_label(card, label, m_font_body, usable ? C_TEXT : C_TEXT3, true);
            if (usable) {
                lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_add_event_cb(card, focus_click_cb, LV_EVENT_CLICKED, this);
                addFocus(card, FKind::Button, [this, i]() {
                    if ((int)i == m_selected) return;
                    m_selected = (int)i;
                    refreshDiskSelection();
                });
            } else {
                addFocus(card, FKind::Button, nullptr);
                updateFocusEnabled(card, false);
            }
            m_disk_cards.push_back(card);
            (void)lbl;
        }
    }
    refreshDiskSelection();
    m_disk_hint_lbl = mk_label(page, "", m_font_small, C_TEXT3, true);
    lv_obj_set_style_text_align(m_disk_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
    if (m_tiny) lv_obj_add_flag(m_disk_hint_lbl, LV_OBJ_FLAG_HIDDEN);
    refreshDiskSelection();
}

void Wizard::buildProbePage(lv_obj_t *page)
{
    lv_obj_t *card = mk_panel(page);
    lv_obj_set_width(card, lv_pct(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    m_probe_summary = mk_label(card, "", m_font_body, C_TEXT, true);
    std::string s;
    const Json &t = m_probe["target"];
    const Json &ud = m_probe["userdata"];
    const Json &sd = m_probe["sd"];
    const Json &boot = m_probe["boot_source"];
    const Json &con = m_probe["constraints"];
    const Json &android = m_probe["android"];
    s += "目标  " + t.str("path") + "  " + t.str("model") + "\n";
    s += "总线  " + t.str("bus") + "    容量  " + humanBytes(t.integer("size_bytes")) + "\n";
    s += "serial  " + m_serial + "\n";
    s += "userdata  " + ud.str("path") + "  (" + humanBytes(ud.integer("sectors") * 512) + ")\n";
    s += std::string("已安装  ") + (m_probe.boolean("installed") ? "是" : "否");
    if (reuseExisting()) s += "    布局  复用现有 ESP + ARMDECK（不调整 userdata）";
    else s += "    布局  新建 ESP + ARMDECK（原地缩小 userdata 尾部，保留原 GPT 类型/GUID）";
    s += "\n";
    if (android.isObject() && !android.empty()) {
        if (android.boolean("present")) {
            s += "Android  已检测到  userdata " + android.str("userdata") +
                 "  (" + humanBytes(android.integer("userdata_bytes")) + ")";
            if (android.boolean("linux_installed")) s += "  Linux 已安装";
            s += "\n";
            std::string meta = jsonText(android["metadata_candidates"]);
            if (!meta.empty()) s += "Android metadata 候选  " + meta + "\n";
        } else {
            s += "Android  未检测到\n";
        }
    }
    s += "\n";
    if (!sd.empty()) {
        std::string sd_ar = sd.str("data");
        if (sd_ar.empty()) sd_ar = sd.str("system");
        s += "SD 来源  ESP " + sd.str("esp") + "  ARMDECK " + sd_ar + "\n";
    } else {
        s += "SD 来源  未检测到 ArmDeck SD\n";
    }
    s += systemImageSummary() + "\n";
    s += "启动文件  " + boot.str("path") + "  " + humanBytes(boot.integer("bytes")) + "\n";
    long long minUd = con.integer("min_userdata_bytes");
    if (minUd < (8LL << 30)) minUd = 8LL << 30;
    s += "约束  ESP >= " + humanBytes(con.integer("min_esp_bytes")) +
         "，ARMDECK >= " + humanBytes(con.integer("min_data_bytes")) +
         "，userdata >= " + humanBytes(minUd);
    lv_label_set_text(m_probe_summary, s.c_str());

    if (reuseExisting()) {
        lv_obj_t *reuse = mk_label(page,
            "检测到已有 ArmDeck 内置结构，将复用现有 ESP/ARMDECK 分区，不调整 userdata，Android 数据保留。",
            m_font_body, C_WARN, true);
        (void)reuse;
    } else if (needsAndroidChoice()) {
        lv_obj_t *hint = mk_label(page,
            "下一步需要选择 Android 数据处理方式：清空 Android 数据（推荐）或保留 Android 数据（风险选项）。",
            m_font_small, C_WARN, true);
        (void)hint;
    }

    std::string warn;
    if (m_probe.boolean("installed") && !reuseExisting())
        warn += "已检测到内置 Linux。V1 不支持重装；请使用 update-boot 更新启动文件。\n";
    std::string missing = jsonText(m_probe["missing_tools"]);
    if (!missing.empty()) warn += "缺少工具：" + missing + "\n";
    if (sd.empty()) warn += "没有检测到 ArmDeck SD；请先插卡并从 SD 启动。\n";
    if (!m_serial.empty()) warn += "安装时需输入 serial：" + m_serial + "\n";
    m_probe_warn = mk_label(page, warn, m_font_small, C_WARN, true);
    if (warn.empty()) lv_obj_add_flag(m_probe_warn, LV_OBJ_FLAG_HIDDEN);
}

void Wizard::buildAndroidPage(lv_obj_t *page)
{
    lv_obj_t *intro = mk_label(page,
        "检测到目标盘包含 Android 数据。请选择处理方式（必须明确选择，默认不选中）：",
        m_font_body, C_TEXT, true);
    (void)intro;

    auto addOption = [&](bool keep, const std::string &title, const std::string &body) {
        lv_obj_t *card = mk_panel(page);
        lv_obj_set_width(card, lv_pct(100));
        lv_obj_set_height(card, LV_SIZE_CONTENT);
        lv_obj_set_layout(card, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(card, px(6), 0);

        lv_obj_t *head = mk_obj(card);
        lv_obj_set_width(head, lv_pct(100));
        lv_obj_set_height(head, LV_SIZE_CONTENT);
        lv_obj_set_layout(head, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(head, px(10), 0);

        lv_obj_t *radio = mk_obj(head);
        lv_obj_set_size(radio, px(20), px(20));
        lv_obj_set_style_radius(radio, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(radio, 2, 0);
        lv_obj_set_style_border_color(radio, lv_color_hex(C_TEXT2), 0);
        lv_obj_set_style_bg_opa(radio, LV_OPA_TRANSP, 0);
        lv_obj_t *dot = mk_obj(radio);
        lv_obj_set_size(dot, px(10), px(10));
        lv_obj_center(dot);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(C_ACCENT), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_TRANSP, 0);

        lv_obj_t *tl = mk_label(head, title, m_font_body, C_TEXT, true);
        lv_obj_set_flex_grow(tl, 1);
        lv_obj_set_width(tl, 0);
        lv_obj_t *bl = mk_label(card, body, m_font_small, C_TEXT2, true);
        lv_obj_set_width(bl, lv_pct(100));

        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(card, focus_click_cb, LV_EVENT_CLICKED, this);
        addFocus(card, FKind::Row, [this, keep]() {
            if (keep) confirmAndroidKeep();
            else selectAndroidMode("wipe");
        });
        if (keep) {
            m_android_keep_row = card;
            m_android_keep_dot = dot;
        } else {
            m_android_wipe_row = card;
            m_android_wipe_dot = dot;
        }
    };

    addOption(false,
        "A. 推荐：清空 Android 数据（Android 系统保留，可正常启动）",
        "- 会清空 Android 应用和数据\n"
        "- Android 系统本身保留\n"
        "- 会删除 Android metadata 加密密钥并清零 userdata 前 8 MiB\n"
        "- 修复后下次启动 Android 应自动格式化/加密 userdata 并进入系统，不需要 Recovery 再清空\n"
        "- 清空的数据无法恢复");
    addOption(true,
        "B. 保留 Android 数据（风险选项）",
        "- 不会主动清空 Android 数据\n"
        "- 为新建 ESP + ARMDECK 会原地缩小 userdata 尾部空间（保留原 GPT 类型/GUID）\n"
        "- 被划给 ESP/ARMDECK 的尾部区域会覆盖其中的 Android 数据，覆盖后无法恢复\n"
        "- 安装后 Android 通常无法启动\n"
        "- 之后通过 ABL/LK“卸载内部储存 Linux”可以恢复 userdata 分区大小，未被覆盖区域的数据通常会保留，但无法保证全部文件完整，已被覆盖部分不能恢复\n"
        "- 请先备份重要数据");

    lv_obj_t *nextLbl = mk_selector_row(page, "下一步", "继续个性化设置", [this]() { doNext(); });
    m_android_next_row = nextLbl ? lv_obj_get_parent(nextLbl) : nullptr;
    refreshAndroidChoice();
}

void Wizard::buildPersonalPage(lv_obj_t *page)
{
    static const char *locale_labels[] = {"保持镜像默认", "中文（zh_CN.UTF-8）", "English（en_US.UTF-8）"};
    std::string locText = locale_labels[std::max(0, std::min(2, m_locale_idx))];
    m_locale_lbl = mk_selector_row(page, "系统语言", locText, [this]() {
        std::vector<std::string> opts = {"保持镜像默认", "中文（zh_CN.UTF-8）", "English（en_US.UTF-8）"};
        openChoice("系统语言", opts, m_locale_idx, [this](int idx) {
            if (idx < 0) return;
            m_locale_idx = idx;
            const char *labels[] = {"保持镜像默认", "中文（zh_CN.UTF-8）", "English（en_US.UTF-8）"};
            if (m_locale_lbl) {
                std::string t = std::string(labels[idx]) + "  >";
                lv_label_set_text(m_locale_lbl, t.c_str());
            }
        });
    });
    m_tz_lbl = mk_selector_row(page, "时区",
        (m_tz_idx >= 0 && m_tz_idx < (int)m_tz_labels.size()) ? m_tz_labels[m_tz_idx] : "保持镜像默认",
        [this]() {
            openChoice("选择时区", m_tz_labels, m_tz_idx, [this](int idx) {
                if (idx < 0) return;
                m_tz_idx = idx;
                if (m_tz_lbl) {
                    std::string t = m_tz_labels[idx] + "  >";
                    lv_label_set_text(m_tz_lbl, t.c_str());
                }
            });
        });
    m_session_lbl = mk_selector_row(page, "默认会话",
        (m_session_idx >= 0 && m_session_idx < (int)m_session_labels.size()) ? m_session_labels[m_session_idx] : "保持镜像默认",
        [this]() {
            openChoice("默认会话", m_session_labels, m_session_idx, [this](int idx) {
                if (idx < 0) return;
                m_session_idx = idx;
                if (m_session_lbl) {
                    std::string t = m_session_labels[idx] + "  >";
                    lv_label_set_text(m_session_lbl, t.c_str());
                }
            });
        });
    m_hostname_ta = mk_text_area(page, "主机名（留空保持镜像默认）", m_hostname, 63);
    m_auto_lbl = mk_selector_row(page, "自动登录 armdeck 用户（需要默认会话）",
        m_autologin ? "已开启" : "已关闭", [this]() {
            m_autologin = !m_autologin;
            if (m_auto_lbl) lv_label_set_text(m_auto_lbl, m_autologin ? "已开启  >" : "已关闭  >");
        });
    m_copy_home_lbl = mk_selector_row(page, "复制用户数据（/home）",
        m_copyHome ? "已开启" : "已关闭", [this]() {
            m_copyHome = !m_copyHome;
            if (m_copy_home_lbl)
                lv_label_set_text(m_copy_home_lbl, m_copyHome ? "已开启  >" : "已关闭  >");
        });
    m_clone_overlay_lbl = mk_selector_row(page, "复制系统配置（overlay）",
        m_cloneOverlay ? "已开启" : "已关闭", [this]() {
            m_cloneOverlay = !m_cloneOverlay;
            if (m_clone_overlay_lbl)
                lv_label_set_text(m_clone_overlay_lbl, m_cloneOverlay ? "已开启  >" : "已关闭  >");
        });
    lv_obj_t *note = mk_label(page,
        "自动登录默认开启；其余选项保持默认时，只写入 SDDM 自动登录配置（当前生产会话 taiji-compositor），ARMDECKSYS 原样复制。\n"
        "系统语言只影响系统 locale；太极自己的界面语言在太极设置里切换。\n"
        "复制用户数据：从 SD 卡 ARMDECK btrfs 分区复制 /home 到内置存储；不会改写内置 userdata，/home、/var、/etc 的共享数据会保留。关闭时使用镜像自带干净 home。\n"
        "复制系统配置：克隆 SD 卡 @overlayA/@overlayB，会带上旧系统配置，默认关闭。",
        m_font_small, C_TEXT2, true);
    (void)note;
    mk_selector_row(page, "下一步", "进入分区大小", [this]() { doNext(); });
}

void Wizard::buildSizesPage(lv_obj_t *page)
{
    m_esp_lbl = mk_spin_row(page, "ESP 分区", &m_esp, m_min_esp, 8192, "MiB", [this]() { schedulePlan(); });
    m_data_lbl = mk_spin_row(page, "ARMDECK 分区（btrfs，含系统与数据）", &m_data, m_min_data, 2048, "GiB", [this]() { schedulePlan(); });
    auto bindNum = [this](lv_obj_t *lbl, int field) {
        if (!lbl) return;
        lv_obj_t *row = lv_obj_get_parent(lbl);
        int idx = focusIndexByObj(row);
        if (idx >= 0) m_focus[idx].on_ok = [this, field]() { startNumericEdit(field); };
    };
    bindNum(m_esp_lbl, 0);
    bindNum(m_data_lbl, 1);
    m_size_info = mk_label(page, "", m_font_small, C_TEXT2, true);
    m_part_box = mk_panel(page);
    lv_obj_set_width(m_part_box, lv_pct(100));
    lv_obj_set_height(m_part_box, LV_SIZE_CONTENT);
    lv_obj_set_layout(m_part_box, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(m_part_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(m_part_box, px(4), 0);
    mk_selector_row(page, "下一步", "进入危险确认", [this]() { doNext(); });
}

void Wizard::buildConfirmPage(lv_obj_t *page)
{
    std::string parts;
    const Json &t = m_probe["target"];
    for (const Json &o : m_plan["partitions"].items()) {
        char line[256];
        std::string typeLabel = partitionTypeLabel(o);
        snprintf(line, sizeof(line), "p%lld  %s  (%s)\n",
                 o.integer("number"), o.str("name").c_str(), typeLabel.c_str());
        parts += line;
    }
    std::string person;
    auto addPerson = [&person](const std::string &line) {
        if (!person.empty()) person += "\n";
        person += line;
    };
    if (m_locale_idx == 1) addPerson("locale zh_CN.UTF-8");
    else if (m_locale_idx == 2) addPerson("locale en_US.UTF-8");
    if (m_tz_idx > 0 && m_tz_idx < (int)m_tz_values.size() &&
        isZoneinfo(m_tz_values[m_tz_idx]))
        addPerson("timezone " + m_tz_values[m_tz_idx]);
    if (m_session_idx > 0 && m_session_idx < (int)m_session_values.size())
        addPerson("session " + m_session_values[m_session_idx]);
    if (!m_hostname.empty()) addPerson("hostname " + m_hostname);
    addPerson(m_autologin ? "自动登录：开启" : "自动登录：关闭");
    if (needsAndroidChoice() && !m_androidMode.empty())
        addPerson(m_androidMode == "wipe"
                      ? "Android 数据：清空（推荐，Android 系统保留）"
                      : "Android 数据：保留（风险选项）");
    if (reuseExisting())
        addPerson("内置结构：复用现有 ESP/ARMDECK（不调整 userdata，Android 数据保留）");
    addPerson(m_copyHome
                  ? "复制用户数据 /home：开启（从 SD 卡 ARMDECK 分区复制）"
                  : "复制用户数据 /home：关闭（使用镜像默认干净 home）");
    addPerson(m_cloneOverlay
                  ? "复制系统配置 overlay：开启（从 SD 卡 @overlayA/@overlayB 复制）"
                  : "复制系统配置 overlay：关闭");
    if (person.empty()) person = "全部保持镜像默认";
    bool removable = m_selected >= 0 && m_selected < (int)m_disks.size() && m_disks[m_selected].removable;
    std::string summary;
    summary += "目标盘  " + t.str("path") + "  " + t.str("model") +
               (removable ? "  （可移除介质）" : "") + "\n";
    summary += "serial  " + m_serial + "\n";
    summary += "容量  " + humanBytes(t.integer("size_bytes")) + "\n";
    summary += systemImageSummary() + "\n\n";
    summary += "将创建的分区：\n" + parts + "\n";
    summary += "个性化：\n" + person;
    lv_obj_t *card = mk_panel(page);
    lv_obj_set_width(card, lv_pct(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_t *sum = mk_label(card, summary, m_font_body, C_TEXT, true);
    (void)sum;
    std::string warnText;
    if (reuseExisting()) {
        warnText =
            "检测到已有 ArmDeck 内置结构，将复用现有 ESP/ARMDECK 分区，不调整 userdata，Android 数据保留。\n"
            "目标初始只写入 ARMDECKSYS.A，首次 OTA 更新后才会生成 B 槽；即使当前运行的是 B 槽，也会把 B 槽系统镜像复制到目标 A 槽。\n"
            "仍建议先备份重要数据。此操作不可撤销。";
    } else {
        warnText =
            "安装会原地缩小内置存储的 userdata 尾部空间（保留原 GPT 类型/GUID），并在其后新建 ESP + ARMDECK 分区；/home、/var、/etc 的共享数据会保留。\n"
            "目标初始只写入 ARMDECKSYS.A，首次 OTA 更新后才会生成 B 槽；即使当前运行的是 B 槽，也会把 B 槽系统镜像复制到目标 A 槽。\n";
        if (m_androidMode == "wipe")
            warnText += "Android 数据：会清空 Android 应用和数据（Android 系统保留），会删除 Android metadata 加密密钥并清零 userdata 前 8 MiB；修复后下次启动 Android 应自动格式化/加密 userdata 并进入系统，不需要 Recovery 再清空；清空的数据无法恢复。\n";
        else if (m_androidMode == "keep")
            warnText += "Android 数据：保留数据（风险选项）；原地缩小 userdata 尾部并新建 ESP/ARMDECK 时，被划给 ESP/ARMDECK 的尾部区域会覆盖 Android 数据，安装后 Android 通常无法启动；之后可通过 ABL/LK“卸载内部储存 Linux”恢复 userdata 分区大小，但无法保证数据完整。\n";
        warnText += "写入测试只在尾部待新建分区区域进行，不会改写保留的 userdata；仍建议先备份。此操作不可撤销。";
    }
    lv_obj_t *warn = mk_label(page, warnText, m_font_small, C_DANGER, true);
    (void)warn;
    lv_obj_t *imglbl = mk_label(page, systemImageSummary(), m_font_small, C_TEXT2, true);
    (void)imglbl;
    lv_obj_t *lbl = mk_label(page, "输入目标盘 serial 或 ERASE 继续：", m_font_small, C_TEXT2, true);
    (void)lbl;
    m_confirm_ta = mk_text_area(page, "serial", m_confirm_text, 64);
    m_confirm_hint = mk_label(page, "提示：也可输入 ERASE", m_font_small, C_TEXT3, true);
}

void Wizard::buildInstallPage(lv_obj_t *page)
{
    m_install_panel = mk_obj(page);
    lv_obj_set_pos(m_install_panel, 0, 0);
    lv_obj_set_size(m_install_panel, lv_pct(100), lv_pct(100));

    int pw = lv_obj_get_width(m_content);
    int ph = lv_obj_get_height(m_content);
    m_progress = mk_obj(m_install_panel);
    lv_obj_set_pos(m_progress, 0, 0);
    lv_obj_set_size(m_progress, pw, px(28));
    lv_obj_set_style_bg_color(m_progress, lv_color_hex(C_PANEL), 0);
    lv_obj_set_style_bg_opa(m_progress, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(m_progress, 1, 0);
    lv_obj_set_style_border_color(m_progress, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_radius(m_progress, px(8), 0);
    m_progress_fill = mk_obj(m_progress);
    lv_obj_set_pos(m_progress_fill, 0, 0);
    lv_obj_set_size(m_progress_fill, 1, px(26));
    lv_obj_set_style_bg_color(m_progress_fill, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_bg_opa(m_progress_fill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(m_progress_fill, px(7), 0);
    m_progress_lbl = mk_label(m_progress, "0%", m_font_small, C_TEXT, false);
    lv_obj_center(m_progress_lbl);

    m_install_step = mk_label(m_install_panel, "准备安装…", m_font_small, C_TEXT2, false);
    lv_obj_set_pos(m_install_step, 0, px(36));
    lv_obj_set_width(m_install_step, pw);

    m_log = lv_textarea_create(m_install_panel);
    lv_obj_remove_style_all(m_log);
    lv_obj_set_pos(m_log, 0, px(66));
    int log_h = ph - px(66) - px(64);
    if (log_h < px(60)) log_h = px(60);
    lv_obj_set_size(m_log, pw, log_h);
    lv_obj_set_style_bg_color(m_log, lv_color_hex(C_PANEL), 0);
    lv_obj_set_style_bg_opa(m_log, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(m_log, 1, 0);
    lv_obj_set_style_border_color(m_log, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_radius(m_log, px(10), 0);
    lv_obj_set_style_pad_all(m_log, px(10), 0);
    lv_obj_set_style_text_font(m_log, m_font_small, 0);
    lv_obj_set_style_text_color(m_log, lv_color_hex(C_TEXT2), 0);
    lv_obj_add_flag(m_log, LV_OBJ_FLAG_SCROLLABLE);

    m_cancel_btn = mk_button(m_install_panel, "取消安装  (B / Esc)", [this]() { showCancelConfirm(); },
                             false, px(220));
    lv_obj_align(m_cancel_btn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);

    m_done_panel = mk_obj(page);
    lv_obj_set_pos(m_done_panel, 0, 0);
    lv_obj_set_size(m_done_panel, lv_pct(100), lv_pct(100));
    lv_obj_set_layout(m_done_panel, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(m_done_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(m_done_panel, px(12), 0);
    lv_obj_add_flag(m_done_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *dpanel = mk_panel(m_done_panel);
    lv_obj_set_width(dpanel, lv_pct(100));
    lv_obj_set_height(dpanel, LV_SIZE_CONTENT);
    m_done_lbl = mk_label(dpanel, "", m_font_body, C_TEXT, true);
    lv_obj_t *row = mk_obj(m_done_panel);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, px(54));
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, px(12), 0);
    mk_button(row, "立即重启  (A / Enter)", [this]() { rebootNow(); }, true, px(220));
    mk_button(row, "稍后  (B / Esc)", [this]() { if (m_quit) m_quit(); }, false, px(190));
}

void Wizard::updateHeader()
{
    static const char *titles[] = {"初始设置", "内部存储", "确认目标盘", "Android 数据", "个性化设置", "分区大小", "危险确认", "安装到内置存储"};
    static const char *subs[] = {
        "第一次安装需要完成几项步骤，请先阅读安装说明与必读文档。",
        "将安装到检测到的内部存储；请确认目标盘正确。",
        "检查型号、序列号、SD 来源和系统镜像。",
        "请选择如何处理 Android 应用和数据；必须明确选择后才能继续。",
        "所有选项都可以保持镜像默认；默认只写入 SDDM 自动登录配置，不修改 ARMDECKSYS。",
        "两分区：ESP 512 MiB + ARMDECK(btrfs) 16 GiB；按下 A 输入数字，左右键微调。",
        "请确认目标盘；安装会原地缩小 userdata 尾部空间（保留原 GPT 类型/GUID）并新建 ESP + ARMDECK，/home、/var、/etc 共享数据保留。",
        "安装期间不要断电或拔出 SD 卡。",
    };
    int i = std::max(0, std::min((int)PageCount - 1, m_page));
    bool needAndroid = needsAndroidChoice();
    int total = needAndroid ? 8 : 7;
    int shown = i + 1;
    if (!needAndroid && i > (int)PageAndroid) shown -= 1;
    if (m_step) {
        char b[64];
        snprintf(b, sizeof(b), "第 %d / %d 步", shown, total);
        lv_label_set_text(m_step, b);
    }
    if (m_title) lv_label_set_text(m_title, titles[i]);
    if (m_sub) lv_label_set_text(m_sub, subs[i]);
}

void Wizard::updateNav()
{
    const char *confirm = m_padFamily == PadFamily::PlayStation ? "×" : "A";
    const char *back = m_padFamily == PadFamily::PlayStation ? "○" : "B";
    if (m_backLbl) {
        std::string t = std::string(m_page == PageWelcome ? "退出  (" : "返回  (") +
                        back + " / Esc)";
        lv_label_set_text(m_backLbl, t.c_str());
    }
    if (m_nextLbl) {
        const char *verb = m_page == PageWelcome ? "开始  (" :
                           (m_page == PageConfirm ? "开始安装  (" : "下一步  (");
        std::string t = std::string(verb) + confirm + " / Enter)";
        lv_label_set_text(m_nextLbl, t.c_str());
    }
    int mx = m_tiny ? 8 : px(36);
    int footer_y = m_winH - (m_tiny ? 6 : px(24)) - px(50);
    auto fitBtn = [&](lv_obj_t *btn, lv_obj_t *lbl, int minW) -> int {
        if (!btn || !lv_obj_is_valid(btn)) return 0;
        int need = minW;
        if (lbl) {
            lv_point_t sz;
            lv_text_get_size(&sz, lv_label_get_text(lbl), m_font_body, 0, 0,
                             LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            need = std::max(need, (int)sz.x + px(36));
        }
        lv_obj_set_width(btn, need);
        return need;
    };
    if (m_page == PageInstall) {
        if (m_done_panel && lv_obj_is_valid(m_done_panel)) {
            lv_obj_t *drow = lv_obj_get_child(m_done_panel, 1);
            lv_obj_t *b0 = drow ? lv_obj_get_child(drow, 0) : nullptr;
            lv_obj_t *b1 = drow ? lv_obj_get_child(drow, 1) : nullptr;
            lv_obj_t *l0 = b0 ? lv_obj_get_child(b0, 0) : nullptr;
            lv_obj_t *l1 = b1 ? lv_obj_get_child(b1, 0) : nullptr;
            if (l0) lv_label_set_text(l0, (std::string("立即重启  (") + confirm + " / Enter)").c_str());
            if (l1) lv_label_set_text(l1, (std::string("稍后  (") + back + " / Esc)").c_str());
            fitBtn(b0, l0, px(220));
            fitBtn(b1, l1, px(190));
        }
        if (m_cancel_btn && lv_obj_is_valid(m_cancel_btn)) {
            lv_obj_t *l = lv_obj_get_child(m_cancel_btn, 0);
            if (l) lv_label_set_text(l, (std::string("取消安装  (") + back + " / Esc)").c_str());
            int cw = fitBtn(m_cancel_btn, l, px(190));
            lv_obj_align(m_cancel_btn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
            (void)cw;
        }
        if (m_backBtn) lv_obj_add_flag(m_backBtn, LV_OBJ_FLAG_HIDDEN);
        if (m_nextBtn) lv_obj_add_flag(m_nextBtn, LV_OBJ_FLAG_HIDDEN);
        if (m_cancel_btn) {
            if (m_done) lv_obj_add_flag(m_cancel_btn, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_remove_flag(m_cancel_btn, LV_OBJ_FLAG_HIDDEN);
            updateFocusEnabled(m_cancel_btn, m_installing && !m_done);
        }
        return;
    }
    if (m_backBtn) {
        lv_obj_remove_flag(m_backBtn, LV_OBJ_FLAG_HIDDEN);
        int bw = fitBtn(m_backBtn, m_backLbl, px(150));
        lv_obj_set_pos(m_backBtn, mx, footer_y);
        (void)bw;
        updateFocusEnabled(m_backBtn, !m_busy);
    }
    if (m_nextBtn) {
        int nw = fitBtn(m_nextBtn, m_nextLbl, px(190));
        lv_obj_set_pos(m_nextBtn, m_winW - mx - nw, footer_y);
    }
    if (m_nextBtn) {
        if (m_page == PagePersonal || m_page == PageSizes || m_page == PageAndroid) {
            lv_obj_add_flag(m_nextBtn, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(m_nextBtn, LV_OBJ_FLAG_HIDDEN);
            bool enabled = !m_busy && !m_installing;
            if (m_page == PageDisk) {
                enabled = enabled && m_selected >= 0 && m_selected < (int)m_disks.size() &&
                          targetUsable(m_disks[m_selected]);
            } else if (m_page == PageProbe) {
                bool installedBlock = m_probe.boolean("installed") && !reuseExisting();
                enabled = enabled && jsonText(m_probe["missing_tools"]).empty() &&
                          !installedBlock && !m_probe["sd"].empty();
            } else if (m_page == PageAndroid) {
                enabled = enabled &&
                          (m_androidMode == "wipe" || m_androidMode == "keep");
            } else if (m_page == PageSizes) {
                enabled = enabled && m_planOk;
            } else if (m_page == PageConfirm) {
                std::string want = m_serial;
                enabled = enabled && !m_confirm_text.empty() &&
                          (m_confirm_text == want || m_confirm_text == "ERASE");
            }
            updateFocusEnabled(m_nextBtn, enabled);
        }
    }
}

void Wizard::setBusy(bool busy, const std::string &text)
{
    m_busy = busy;
    if (m_busy) {
        lv_label_set_text(m_busy_lbl, text.c_str());
        lv_obj_remove_flag(m_busy_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(m_busy_lbl);
    } else if (m_busy_lbl && lv_obj_is_valid(m_busy_lbl)) {
        lv_obj_add_flag(m_busy_lbl, LV_OBJ_FLAG_HIDDEN);
    }
    updateNav();
}

bool Wizard::targetUsable(const DiskInfo &d) const
{
    return !d.removable && d.has_userdata && !d.is_root && !d.mounted && !d.installed;
}

std::string Wizard::disabledReason(const DiskInfo &d) const
{
    if (d.removable) return "可移除介质";
    if (d.is_root) return "当前系统盘";
    if (d.mounted) return "已挂载";
    if (!d.has_userdata) return "没有 userdata";
    if (d.installed) return "已安装";
    return "不可用";
}

std::string Wizard::selectedTarget() const
{
    if (m_selected < 0 || m_selected >= (int)m_disks.size()) return "";
    return m_disks[m_selected].path;
}

bool Wizard::reuseExisting() const
{
    return m_probe.boolean("reuse_existing");
}

bool Wizard::needsAndroidChoice() const
{
    return !reuseExisting() && m_probe["android"].boolean("present");
}

void Wizard::refreshAndroidChoice()
{
    auto setDot = [&](lv_obj_t *dot, bool on) {
        if (!dot || !lv_obj_is_valid(dot)) return;
        lv_obj_set_style_bg_opa(dot, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    };
    setDot(m_android_wipe_dot, m_androidMode == "wipe");
    setDot(m_android_keep_dot, m_androidMode == "keep");
    if (m_android_next_row && lv_obj_is_valid(m_android_next_row))
        updateFocusEnabled(m_android_next_row, !m_androidMode.empty());
}

void Wizard::selectAndroidMode(const std::string &mode)
{
    if (mode != "wipe" && mode != "keep") return;
    m_androidMode = mode;
    refreshAndroidChoice();
    updateNav();
}

void Wizard::confirmAndroidKeep()
{
    if (m_overlay_open) return;
    showOverlay("确认保留 Android 数据？",
        "保留 Android 数据是风险选项：为新建 ESP + ARMDECK 会原地缩小 userdata 尾部空间（保留原 GPT 类型/GUID），尾部区域会覆盖其中的 Android 数据且无法恢复，安装后 Android 通常无法启动；之后可通过 ABL/LK“卸载内部储存 Linux”恢复 userdata 分区大小，但无法保证数据完整。\n"
        "请确认已备份重要数据，并了解被覆盖部分不能恢复。",
        {"返回", "确认保留"}, 0, [this](int result) {
            if (result == 1) {
                m_androidMode = "keep";
                refreshAndroidChoice();
                updateNav();
            }
        });
}

std::vector<std::string> Wizard::androidArgs() const
{
    if (m_androidMode == "wipe" || m_androidMode == "keep")
        return {"--android-data=" + m_androidMode};
    return {};
}

std::string Wizard::systemImagePath() const
{
    return trimCopy(m_probe["system_image"].str("path"));
}

long long Wizard::systemImageBytes() const
{
    const Json &sys = m_probe["system_image"];
    return sys.type == Json::Object ? sys.integer("bytes") : 0;
}

std::string Wizard::systemImageSlot() const
{
    const Json &sys = m_probe["system_image"];
    if (sys.type != Json::Object) return "";
    if (sys.has("slot")) return trimCopy(sys.str("slot"));
    return slotFromSystemImagePath(sys.str("path"));
}

std::string Wizard::systemImageSummary() const
{
    std::string path = systemImagePath();
    if (path.empty()) return "将复制的源系统镜像：未检测到";
    std::string slot = systemImageSlot();
    std::string text = "将复制的源系统镜像：槽位 " + (slot.empty() ? std::string("未知") : slot) +
                       "（" + path;
    long long bytes = systemImageBytes();
    if (bytes > 0) text += "，" + humanBytes(bytes);
    text += "）";
    return text;
}

void Wizard::loadDisks()
{
    if (m_busy) return;
    setBusy(true, "正在读取磁盘列表…");
    Json out;
    std::string err;
    std::vector<std::string> args = {"disks", "--json"};
    if (!m_cli.runJson(args, &out, &err, 30000)) {
        setBusy(false);
        notify("读取磁盘失败", err);
        return;
    }
    m_disks.clear();
    m_selected = -1;
    for (const Json &o : out["disks"].items()) {
        DiskInfo d;
        d.path = o.str("path");
        d.bus = o.str("bus");
        d.model = o.str("model");
        d.serial = o.str("serial");
        d.userdata = o.str("userdata");
        d.warnings = o.str("warnings");
        d.size = o.integer("size_bytes");
        d.removable = o.boolean("removable");
        d.mounted = o.boolean("mounted");
        d.is_root = o.boolean("is_root");
        d.has_userdata = o.boolean("has_userdata");
        d.installed = o.boolean("installed");
        d.recommended = o.boolean("recommended");
        m_disks.push_back(d);
    }
    int chosen = -1;
    for (int i = 0; i < (int)m_disks.size(); i++)
        if (!m_disks[i].removable && m_disks[i].has_userdata && targetUsable(m_disks[i])) { chosen = i; break; }
    if (chosen < 0) for (int i = 0; i < (int)m_disks.size(); i++)
        if (!m_disks[i].removable && m_disks[i].has_userdata) { chosen = i; break; }
    if (chosen >= 0) m_selected = targetUsable(m_disks[chosen]) ? chosen : -1;
    setBusy(false);
    if (m_page == PageDisk) buildPage();
    updateHeader();
    updateNav();
}

void Wizard::probeTarget()
{
    std::string target = selectedTarget();
    if (target.empty()) return;
    setBusy(true, "正在探测 " + target + "…");
    Json out;
    std::string err;
    std::vector<std::string> args = {"probe", "--target", target, "--json"};
    if (!m_cli.runJson(args, &out, &err, 60000)) {
        setBusy(false);
        notify("探测失败", err);
        return;
    }
    m_probe = out;
    m_androidMode.clear();
    m_serial = out["target"].str("serial");
    const Json &con = out["constraints"];
    long long minEsp = con.integer("min_esp_bytes");
    long long minData = con.integer("min_data_bytes");
    long long me = minEsp > 0 ? (minEsp + 1048575) / 1048576 : 128;
    long long md = minData > 0 ? (minData + (1LL << 30) - 1) / (1LL << 30) : 4;
    m_min_esp = (int)std::max(1LL, me);
    m_min_data = (int)std::max(1LL, md);
    if (m_esp < m_min_esp) m_esp = m_min_esp;
    if (m_data < m_min_data) m_data = m_min_data;
    setBusy(false);
    setPage(PageProbe);
}

std::vector<std::string> Wizard::personalArgs() const
{
    std::vector<std::string> a;
    if (m_locale_idx == 1) { a.push_back("--locale"); a.push_back("zh_CN.UTF-8"); }
    else if (m_locale_idx == 2) { a.push_back("--locale"); a.push_back("en_US.UTF-8"); }
    if (m_tz_idx > 0 && m_tz_idx < (int)m_tz_values.size() &&
        isZoneinfo(m_tz_values[m_tz_idx])) {
        a.push_back("--timezone"); a.push_back(m_tz_values[m_tz_idx]);
    }
    if (m_session_idx > 0 && m_session_idx < (int)m_session_values.size()) {
        a.push_back("--session"); a.push_back(m_session_values[m_session_idx]);
    }
    if (!m_hostname.empty()) { a.push_back("--hostname"); a.push_back(m_hostname); }
    if (m_autologin) a.push_back("--autologin");
    else a.push_back("--no-autologin");
    a.push_back(m_copyHome ? "--copy-home" : "--no-copy-home");
    a.push_back(m_cloneOverlay ? "--clone-overlay" : "--no-clone-overlay");
    return a;
}

std::vector<std::string> Wizard::sizeArgs() const
{
    return {"--esp-size", std::to_string(m_esp) + "M",
            "--data-size", std::to_string(m_data) + "G"};
}

void Wizard::refreshPlan()
{
    std::string target = selectedTarget();
    if (target.empty() || m_page != PageSizes) return;
    if (!m_hostname.empty() && !validHostname(m_hostname)) {
        m_planOk = false;
        if (m_size_info) lv_label_set_text(m_size_info,
            "主机名格式无效：只能包含字母、数字和连字符，长度 1-63。");
        updateNav();
        return;
    }
    std::vector<std::string> args = {"plan", "--target", target, "--json"};
    std::vector<std::string> aa = androidArgs();
    args.insert(args.end(), aa.begin(), aa.end());
    std::vector<std::string> sa = sizeArgs();
    args.insert(args.end(), sa.begin(), sa.end());
    std::vector<std::string> pa = personalArgs();
    args.insert(args.end(), pa.begin(), pa.end());
    Json out;
    std::string err;
    if (!m_cli.runJson(args, &out, &err, 60000)) {
        m_planOk = false;
        if (m_size_info) lv_label_set_text(m_size_info, ("布局计算失败：" + err).c_str());
        updateNav();
        return;
    }
    m_plan = out;
    m_planOk = true;
    if (m_part_box) {
        lv_obj_clean(m_part_box);
        lv_obj_update_layout(m_part_box);
        for (const Json &o : out["partitions"].items()) {
            char line[256];
            std::string typeLabel = partitionTypeLabel(o);
            snprintf(line, sizeof(line), "p%lld   %s   (%s)   %.0f - %.0f",
                     o.integer("number"), o.str("name").c_str(), typeLabel.c_str(),
                     o.number("start"), o.number("end"));
            lv_obj_t *l = mk_label(m_part_box, line, m_font_small, C_TEXT, false);
            lv_obj_set_width(l, lv_pct(100));
        }
    }
    long long userdata = out.integer("userdata_size_bytes");
    long long minUd = m_probe["constraints"].integer("min_userdata_bytes");
    const long long kMinUserdata = 8LL << 30;
    if (minUd < kMinUserdata) minUd = kMinUserdata;
    std::string info = out.boolean("reuse_existing")
        ? "复用现有 ESP + ARMDECK 分区，不调整 userdata，Android 数据保留。\nuserdata 剩余："
        : "userdata 剩余：";
    info += humanBytes(userdata);
    if (minUd > 0 && userdata < minUd) {
        m_planOk = false;
        info += "　不足：至少需要 " + humanBytes(minUd);
    } else if (minUd > 0) {
        info += "　（下限 " + humanBytes(minUd) + "）";
    }
    std::string ad = out.str("android_data");
    if (ad == "wipe") info += "\nAndroid 数据：清空";
    else if (ad == "keep") info += "\nAndroid 数据：保留（风险选项）";
    else if (ad == "unset") info += "\nAndroid 数据：未选择";
    const Json &cust = out["customize"];
    std::vector<std::string> changed;
    std::string loc = cust.str("locale"), tz = cust.str("timezone");
    std::string se = cust.str("session"), hn = cust.str("hostname");
    std::string al = cust.str("autologin");
    if (!loc.empty() && loc != "keep") changed.push_back("语言 " + loc);
    if (!tz.empty() && tz != "keep") changed.push_back("时区 " + tz);
    if (!se.empty() && se != "keep") changed.push_back("会话 " + se);
    if (!hn.empty() && hn != "keep") changed.push_back("主机名 " + hn);
    if (!al.empty() && al != "keep") changed.push_back("自动登录");
    info += "\n个性化：";
    if (changed.empty()) info += "保持镜像默认";
    else {
        for (size_t i = 0; i < changed.size(); i++) {
            if (i) info += "，";
            info += changed[i];
        }
    }
    for (const Json &w : out["warnings"].items()) {
        if (w.isString()) info += "\n警告：" + w.s;
    }
    if (m_size_info) lv_label_set_text(m_size_info, info.c_str());
    updateNav();
}

void Wizard::schedulePlan()
{
    if (m_page != PageSizes) return;
    m_planOk = false;
    updateNav();
    m_plan_pending = true;
    m_plan_due = lv_tick_get() + 300;
}

void Wizard::startInstall()
{
    if (m_installing || m_cli.installRunning()) return;
    std::string target = selectedTarget();
    std::string token = m_confirm_text;
    if (target.empty() || token.empty()) return;
    if (needsAndroidChoice() && m_androidMode.empty()) {
        notify("需要选择 Android 数据处理方式",
               "请返回上一步选择清空 Android 数据（推荐）或保留 Android 数据（风险选项）。");
        return;
    }
    std::vector<std::string> args = {"install", "--target", target, "--yes",
        "--confirm-wipe", token, "--json-events"};
    std::vector<std::string> aa = androidArgs();
    args.insert(args.end(), aa.begin(), aa.end());
    std::vector<std::string> sa = sizeArgs();
    args.insert(args.end(), sa.begin(), sa.end());
    std::vector<std::string> pa = personalArgs();
    args.insert(args.end(), pa.begin(), pa.end());
    if (!m_cli.startInstall(args)) {
        m_installing = false;
        showInstallError(1, "无法启动安装器");
        return;
    }
    m_install_gen = m_cli.generation();
    m_installing = true;
    m_done = false;
    m_errorShown = false;
    m_lastError.clear();
    m_lastErrorCode = 0;
    m_progress_val = 0;
    m_log_text.clear();
    setPage(PageInstall);
    if (m_progress_fill && m_progress) lv_obj_set_width(m_progress_fill, 1);
    if (m_progress_lbl) lv_label_set_text(m_progress_lbl, "0%");
    if (m_install_step) lv_label_set_text(m_install_step, "正在启动安装器…");
    if (m_log) lv_textarea_set_text(m_log, "");
    if (m_cancel_btn) {
        lv_obj_remove_flag(m_cancel_btn, LV_OBJ_FLAG_HIDDEN);
        updateFocusEnabled(m_cancel_btn, true);
    }
    updateHeader();
    updateNav();
}

void Wizard::resetInstallUi()
{
    m_progress_val = 0;
    if (m_progress_fill && m_progress) lv_obj_set_width(m_progress_fill, 1);
    if (m_progress_lbl) lv_label_set_text(m_progress_lbl, "0%");
    if (m_install_step) lv_label_set_text(m_install_step, "准备安装…");
    if (m_log) lv_textarea_set_text(m_log, "");
    m_log_text.clear();
    if (m_install_panel) lv_obj_remove_flag(m_install_panel, LV_OBJ_FLAG_HIDDEN);
    if (m_done_panel) lv_obj_add_flag(m_done_panel, LV_OBJ_FLAG_HIDDEN);
    m_done = false;
}

void Wizard::showCancelConfirm()
{
    if (!m_installing) return;
    showOverlay("取消安装？", "取消会终止安装器并清理临时挂载，确定吗？",
                {"取消安装", "继续安装"}, 0, [this](int result) {
        if (result == 0) doCancelInstall();
    });
}

void Wizard::doCancelInstall()
{
    if (!m_installing) return;
    if (m_install_step) lv_label_set_text(m_install_step, "正在取消安装…");
    if (m_cancel_btn) updateFocusEnabled(m_cancel_btn, false);
    m_cli.cancelInstall();
}

void Wizard::showDone()
{
    if (m_overlay_open) closeOverlay();
    m_done = true;
    m_installing = false;
    m_progress_val = 100;
    if (m_progress_fill && m_progress) lv_obj_set_width(m_progress_fill, lv_obj_get_width(m_progress));
    if (m_progress_lbl) lv_label_set_text(m_progress_lbl, "100%");
    if (m_install_step) lv_label_set_text(m_install_step, "安装完成");
    if (m_install_panel) lv_obj_add_flag(m_install_panel, LV_OBJ_FLAG_HIDDEN);
    if (m_done_panel) lv_obj_remove_flag(m_done_panel, LV_OBJ_FLAG_HIDDEN);
    if (m_done_lbl) {
        std::string t = std::string("安装完成，校验通过。\n") +
            (reuseExisting()
                 ? "已复用现有 ESP/ARMDECK 分区，不调整 userdata，Android 数据保留。\n"
                 : "目标已写入 ARMDECKSYS.A，首次 OTA 更新后才会生成 B 槽。\n") +
            "\n备份目录：" +
            (m_backup.empty() ? std::string("（未返回备份目录）") : m_backup) +
            "\n\n请重启设备，在启动菜单选择「内置」条目。";
        lv_label_set_text(m_done_lbl, t.c_str());
    }
    // Rebuild focus for done buttons.
    m_focus.clear();
    m_focus_idx = 0;
    lv_obj_t *row = lv_obj_get_child(m_done_panel, 1);
    if (row) {
        for (uint32_t i = 0; i < lv_obj_get_child_count(row); i++) {
            lv_obj_t *b = lv_obj_get_child(row, (int)i);
            addFocus(b, FKind::Button, [this, i]() {
                if (i == 0) rebootNow();
                else if (m_quit) m_quit();
            });
        }
    }
    applyFocus();
    updateNav();
}

void Wizard::showInstallError(int code, const std::string &message)
{
    if (m_overlay_open) closeOverlay();
    m_lastError = message;
    m_lastErrorCode = code;
    m_errorShown = true;
    m_installing = false;
    if (m_install_step) lv_label_set_text(m_install_step, ("安装失败：" + message).c_str());
    if (m_log) {
        m_log_text += "ERROR " + std::to_string(code) + ": " + message + "\n";
        lv_textarea_set_text(m_log, m_log_text.c_str());
        lv_textarea_set_cursor_pos(m_log, LV_TEXTAREA_CURSOR_LAST);
    }
    if (code == 5) {
        showOverlay("安装失败", message + "\n\n是否使用 --resume 重试？",
                    {"重试", "返回"}, 0, [this](int result) {
            if (result == 0) {
                if (m_cli.installRunning()) {
                    m_retryPending = true;
                    if (m_install_step) lv_label_set_text(m_install_step, "等待安装器退出后重试…");
                } else {
                    retryInstall();
                }
            } else {
                setPage(PageConfirm);
            }
        });
    } else {
        notify("安装失败", message + "\n\n退出码：" + std::to_string(code),
               [this]() { setPage(PageConfirm); });
    }
}

void Wizard::retryInstall()
{
    if (m_installing || m_cli.installRunning()) return;
    std::string target = selectedTarget();
    if (target.empty()) return;
    std::vector<std::string> args = {"install", "--target", target, "--yes",
        "--confirm-wipe", m_confirm_text, "--json-events", "--resume"};
    std::vector<std::string> aa = androidArgs();
    args.insert(args.end(), aa.begin(), aa.end());
    std::vector<std::string> sa = sizeArgs();
    args.insert(args.end(), sa.begin(), sa.end());
    std::vector<std::string> pa = personalArgs();
    args.insert(args.end(), pa.begin(), pa.end());
    if (!m_cli.startInstall(args)) {
        m_installing = false;
        showInstallError(1, "无法启动安装器");
        return;
    }
    m_install_gen = m_cli.generation();
    m_installing = true;
    m_done = false;
    m_errorShown = false;
    m_lastError.clear();
    m_lastErrorCode = 0;
    m_progress_val = 0;
    if (m_install_panel) lv_obj_remove_flag(m_install_panel, LV_OBJ_FLAG_HIDDEN);
    if (m_done_panel) lv_obj_add_flag(m_done_panel, LV_OBJ_FLAG_HIDDEN);
    if (m_progress_fill && m_progress) lv_obj_set_width(m_progress_fill, 1);
    if (m_progress_lbl) lv_label_set_text(m_progress_lbl, "0%");
    if (m_install_step) lv_label_set_text(m_install_step, "继续安装…");
    updateNav();
}

void Wizard::rebootNow()
{
    if (m_reboot_pid > 0) return;
    pid_t pid = fork();
    if (pid < 0) {
        notify("重启失败", "无法执行系统重启命令。请手动重启。");
        return;
    }
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        auto run = [](const char *exe, char *const argv[]) -> bool {
            pid_t p = fork();
            if (p < 0) return false;
            if (p == 0) {
                execvp(exe, argv);
                _exit(127);
            }
            int st = 0;
            pid_t w;
            do {
                w = waitpid(p, &st, 0);
            } while (w < 0 && errno == EINTR);
            return w == p && WIFEXITED(st) && WEXITSTATUS(st) == 0;
        };
        bool ok = false;
        if (InstallerCli::isRoot()) {
            char *argv[] = {(char *)"systemctl", (char *)"reboot", (char *)nullptr};
            ok = run("systemctl", argv);
        } else {
            char *argv1[] = {(char *)"systemctl", (char *)"reboot", (char *)nullptr};
            ok = run("systemctl", argv1);
            if (!ok) {
                char *argv2[] = {(char *)"sudo", (char *)"-n", (char *)"systemctl",
                                 (char *)"reboot", (char *)nullptr};
                ok = run("sudo", argv2);
            }
        }
        _exit(ok ? 0 : 1);
    }
    m_reboot_pid = pid;
    if (m_install_step) lv_label_set_text(m_install_step, "正在重启…");
}

void Wizard::checkRebootChild()
{
    if (m_reboot_pid <= 0) return;
    int status = 0;
    pid_t w = waitpid(m_reboot_pid, &status, WNOHANG);
    if (w == 0) return;
    if (w < 0 && errno == EINTR) return;
    pid_t done = m_reboot_pid;
    m_reboot_pid = -1;
    if (w == done && !(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        notify("重启失败", "系统重启命令执行失败。请手动重启设备。");
    }
}

void Wizard::showOverlay(const std::string &title, const std::string &text,
                         const std::vector<std::string> &labels, int acceptIndex,
                         std::function<void(int)> onResult)
{
    closeOverlay();
    if (m_num_open) cancelNumericEdit();
    hideKeyboard();
    m_saved_focus = m_focus;
    m_saved_focus_idx = m_focus_idx;
    m_focus.clear();
    m_overlay_result = std::move(onResult);
    m_overlay_open = true;
    m_overlay_choice = false;
    m_overlay = mk_obj(m_root);
    lv_obj_set_pos(m_overlay, 0, 0);
    lv_obj_set_size(m_overlay, m_winW, m_winH);
    lv_obj_set_style_bg_color(m_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(m_overlay, 170, 0);
    lv_obj_add_flag(m_overlay, LV_OBJ_FLAG_CLICKABLE);
    m_overlayCard = mk_panel(m_overlay);
    int cw = std::min(m_winW - px(64), px(760));
    if (cw < px(260)) cw = std::max(px(200), m_winW - px(32));
    lv_obj_set_width(m_overlayCard, cw);
    lv_obj_set_height(m_overlayCard, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(m_overlayCard, px(26), 0);
    lv_obj_set_style_pad_row(m_overlayCard, px(14), 0);
    lv_obj_set_layout(m_overlayCard, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(m_overlayCard, LV_FLEX_FLOW_COLUMN);
    lv_obj_align(m_overlayCard, LV_ALIGN_CENTER, 0, 0);
    lv_obj_t *tl = mk_label(m_overlayCard, title, m_font_title, C_TEXT, true);
    lv_obj_set_width(tl, lv_pct(100));
    lv_obj_t *tx = mk_label(m_overlayCard, text, m_font_body, C_TEXT2, true);
    lv_obj_set_width(tx, lv_pct(100));
    lv_obj_t *row = mk_obj(m_overlayCard);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, px(54));
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, px(12), 0);
    for (size_t i = 0; i < labels.size(); i++) {
        int idx = (int)i;
        mk_button(row, labels[i], [this, idx]() { finishOverlay(idx); }, idx == acceptIndex, px(170));
    }
    m_focus_idx = acceptIndex >= 0 && acceptIndex < (int)m_focus.size() ? acceptIndex : 0;
    applyFocus();
}

void Wizard::openChoice(const std::string &title, const std::vector<std::string> &options,
                        int current, std::function<void(int)> onPick)
{
    closeOverlay();
    if (m_num_open) cancelNumericEdit();
    hideKeyboard();
    m_saved_focus = m_focus;
    m_saved_focus_idx = m_focus_idx;
    m_focus.clear();
    m_overlay_result = [onPick](int r) { if (onPick && r >= 0) onPick(r); };
    m_overlay_open = true;
    m_overlay_choice = true;
    m_overlay = mk_obj(m_root);
    lv_obj_set_pos(m_overlay, 0, 0);
    lv_obj_set_size(m_overlay, m_winW, m_winH);
    lv_obj_set_style_bg_color(m_overlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(m_overlay, 170, 0);
    lv_obj_add_flag(m_overlay, LV_OBJ_FLAG_CLICKABLE);
    m_overlayCard = mk_panel(m_overlay);
    int cw = std::min(m_winW - px(64), px(760));
    int wantH = px(150) + (int)options.size() * px(52);
    int ch = std::min(m_winH - px(80), std::max(px(240), wantH));
    lv_obj_set_size(m_overlayCard, cw, ch);
    int cpad = px(20);
    int cgap = px(10);
    lv_obj_set_style_pad_all(m_overlayCard, cpad, 0);
    lv_obj_set_layout(m_overlayCard, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(m_overlayCard, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(m_overlayCard, cgap, 0);
    lv_obj_align(m_overlayCard, LV_ALIGN_CENTER, 0, 0);
    lv_obj_t *tl = mk_label(m_overlayCard, title, m_font_title, C_TEXT, false);
    lv_obj_set_width(tl, lv_pct(100));
    int title_h = lv_font_get_line_height(m_font_title);
    int row_h = px(54);
    int list_h = ch - cpad * 2 - title_h - row_h - cgap * 2;
    if (list_h < px(60)) list_h = px(60);
    lv_obj_t *list = mk_obj(m_overlayCard);
    lv_obj_set_width(list, lv_pct(100));
    lv_obj_set_height(list, list_h);
    lv_obj_set_style_pad_row(list, px(6), 0);
    lv_obj_set_layout(list, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_width(list, px(5), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(list, lv_color_hex(C_ACCENT), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(list, 160, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(list, LV_RADIUS_CIRCLE, LV_PART_SCROLLBAR);
    for (size_t i = 0; i < options.size(); i++) {
        int idx = (int)i;
        lv_obj_t *b = mk_button(list, options[i], [this, idx]() { finishOverlay(idx); },
                                idx == current, 0);
        lv_obj_set_height(b, px(42));
    }
    lv_obj_t *row = mk_obj(m_overlayCard);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, row_h);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    mk_button(row, "取消", [this]() { finishOverlay(-1); }, false, px(150));
    m_focus_idx = std::max(0, std::min(current, (int)m_focus.size() - 1));
    if (m_focus_idx < 0) m_focus_idx = 0;
    applyFocus();
}

void Wizard::finishOverlay(int result)
{
    auto cb = m_overlay_result;
    m_overlay_result = nullptr;
    closeOverlay();
    if (cb) cb(result);
}

void Wizard::closeOverlay()
{
    if (!m_overlay_open) return;
    if (m_overlay && lv_obj_is_valid(m_overlay)) lv_obj_del(m_overlay);
    m_overlay = nullptr;
    m_overlayCard = nullptr;
    m_overlay_open = false;
    m_overlay_choice = false;
    m_overlay_result = nullptr;
    m_focus = std::move(m_saved_focus);
    m_focus_idx = m_saved_focus_idx;
    if (m_focus_idx >= (int)m_focus.size()) m_focus_idx = 0;
    applyFocus();
}

void Wizard::notify(const std::string &title, const std::string &text,
                    std::function<void()> after)
{
    showOverlay(title, text, {"确定"}, 0, [after](int) { if (after) after(); });
}

void Wizard::doNext()
{
    if (m_overlay_open || m_busy || m_installing) return;
    switch (m_page) {
        case PageWelcome:
            setPage(PageDisk);
            break;
        case PageDisk:
            if (m_selected >= 0 && m_selected < (int)m_disks.size() &&
                targetUsable(m_disks[m_selected]))
                probeTarget();
            break;
        case PageProbe: {
            bool installedBlock = m_probe.boolean("installed") && !reuseExisting();
            if (jsonText(m_probe["missing_tools"]).empty() &&
                !installedBlock && !m_probe["sd"].empty())
                setPage(needsAndroidChoice() ? PageAndroid : PagePersonal);
            break;
        }
        case PageAndroid:
            if (m_androidMode == "wipe" || m_androidMode == "keep")
                setPage(PagePersonal);
            else
                notify("请选择 Android 数据处理方式",
                       "必须明确选择清空 Android 数据（推荐）或保留 Android 数据（风险选项）后才能继续。");
            break;
        case PagePersonal:
            if (!m_hostname.empty() && !validHostname(m_hostname)) {
                notify("主机名无效",
                       "主机名只能包含字母、数字和连字符，长度 1-63，且不能以连字符开头或结尾。");
                return;
            }
            setPage(PageSizes);
            break;
        case PageSizes:
            if (m_planOk) setPage(PageConfirm);
            break;
        case PageConfirm: {
            std::string want = m_serial;
            if (!m_confirm_text.empty() &&
                (m_confirm_text == want || m_confirm_text == "ERASE"))
                startInstall();
            break;
        }
        default:
            break;
    }
}

void Wizard::doBack()
{
    if (m_busy) return;
    if (m_page == PageInstall) {
        if (m_done) { if (m_quit) m_quit(); }
        else if (m_installing) showCancelConfirm();
        else setPage(PageConfirm);
    } else if (m_page == PageWelcome) {
        if (m_quit) m_quit();
    } else {
        int prev = m_page - 1;
        if (m_page == PagePersonal && !needsAndroidChoice()) prev = PageProbe;
        if (prev == PageAndroid && !needsAndroidChoice()) prev = PageProbe;
        setPage(prev);
    }
}

void Wizard::moveRowFocus(int dir)
{
    int n = (int)m_focus.size();
    if (n <= 0) return;
    int idx = (m_focus_idx >= 0 && m_focus_idx < n) ? m_focus_idx : (dir > 0 ? -1 : 0);
    for (int tries = 0; tries < n; tries++) {
        idx = (idx + dir + n) % n;
        lv_obj_t *o = m_focus[idx].obj;
        if (o == m_backBtn || o == m_nextBtn || o == m_cancel_btn) continue;
        if (!m_focus[idx].enabled) continue;
        m_focus_idx = idx;
        applyFocus();
        return;
    }
}

void Wizard::adjustPersonalRow(int dir)
{
    if (m_focus_idx < 0 || m_focus_idx >= (int)m_focus.size()) return;
    lv_obj_t *o = m_focus[m_focus_idx].obj;
    auto isParentOf = [&](lv_obj_t *lbl) {
        return lbl && lv_obj_is_valid(lbl) && lv_obj_get_parent(lbl) == o;
    };
    if (isParentOf(m_locale_lbl)) {
        static const char *labels[] = {"保持镜像默认", "中文（zh_CN.UTF-8）", "English（en_US.UTF-8）"};
        m_locale_idx = (m_locale_idx + dir + 3) % 3;
        lv_label_set_text(m_locale_lbl, (std::string(labels[m_locale_idx]) + "  >").c_str());
    } else if (isParentOf(m_tz_lbl) && !m_tz_values.empty()) {
        int n = (int)m_tz_values.size();
        m_tz_idx = (m_tz_idx + dir + n) % n;
        lv_label_set_text(m_tz_lbl, (m_tz_labels[m_tz_idx] + "  >").c_str());
    } else if (isParentOf(m_session_lbl) && !m_session_values.empty()) {
        int n = (int)m_session_values.size();
        m_session_idx = (m_session_idx + dir + n) % n;
        lv_label_set_text(m_session_lbl, (m_session_labels[m_session_idx] + "  >").c_str());
    } else if (isParentOf(m_auto_lbl)) {
        m_autologin = !m_autologin;
        lv_label_set_text(m_auto_lbl, m_autologin ? "已开启  >" : "已关闭  >");
    } else if (isParentOf(m_copy_home_lbl)) {
        m_copyHome = !m_copyHome;
        lv_label_set_text(m_copy_home_lbl, m_copyHome ? "已开启  >" : "已关闭  >");
    } else if (isParentOf(m_clone_overlay_lbl)) {
        m_cloneOverlay = !m_cloneOverlay;
        lv_label_set_text(m_clone_overlay_lbl, m_cloneOverlay ? "已开启  >" : "已关闭  >");
    }
    updateNav();
}

void Wizard::refreshDiskSelection()
{
    for (size_t i = 0; i < m_disk_cards.size(); i++) {
        lv_obj_t *c = m_disk_cards[i];
        if (!c || !lv_obj_is_valid(c)) continue;
        bool sel = (int)i == m_selected;
        lv_obj_set_style_border_color(c, lv_color_hex(sel ? C_ACCENT : C_BORDER), 0);
        lv_obj_set_style_border_width(c, sel ? 2 : 1, 0);
    }
    if (m_disk_hint_lbl && lv_obj_is_valid(m_disk_hint_lbl)) {
        if (m_selected >= 0 && m_selected < (int)m_disks.size() &&
            targetUsable(m_disks[m_selected]))
            lv_label_set_text(m_disk_hint_lbl,
                "写入测试只在尾部待新建分区区域进行，不改写保留的 userdata；仍建议先备份。");
        else
            lv_label_set_text(m_disk_hint_lbl, "");
    }
    if (m_selected >= 0 && m_selected < (int)m_disk_cards.size()) {
        lv_obj_t *c = m_disk_cards[m_selected];
        if (c && lv_obj_is_valid(c)) lv_obj_scroll_to_view(c, LV_ANIM_OFF);
    }
    updateNav();
}

void Wizard::cycleDisk(int dir)
{
    std::vector<int> usable;
    for (int i = 0; i < (int)m_disks.size(); i++)
        if (targetUsable(m_disks[i])) usable.push_back(i);
    if (usable.empty()) return;
    int pos = -1;
    for (int i = 0; i < (int)usable.size(); i++)
        if (usable[i] == m_selected) { pos = i; break; }
    if (pos < 0) pos = dir > 0 ? -1 : 0;
    int next = (pos + dir + (int)usable.size()) % (int)usable.size();
    if (m_selected == usable[next]) return;
    m_selected = usable[next];
    refreshDiskSelection();
}

void Wizard::numRange(int *minv, int *maxv, const char **unit) const
{
    if (m_num_field == 0) {
        *minv = m_min_esp; *maxv = 8192; *unit = "MiB";
    } else {
        *minv = m_min_data; *maxv = 2048; *unit = "GiB";
    }
}

int Wizard::spinFieldByObj(lv_obj_t *o) const
{
    if (!o) return -1;
    if (m_esp_lbl && lv_obj_is_valid(m_esp_lbl) && lv_obj_get_parent(m_esp_lbl) == o) return 0;
    if (m_data_lbl && lv_obj_is_valid(m_data_lbl) && lv_obj_get_parent(m_data_lbl) == o) return 1;
    return -1;
}

void Wizard::numericRefreshLabel()
{
    int minv, maxv; const char *unit = "";
    numRange(&minv, &maxv, &unit);
    lv_obj_t *lbl = m_num_field == 0 ? m_esp_lbl : m_data_lbl;
    if (!lbl || !lv_obj_is_valid(lbl)) return;
    std::string num = m_num_text.empty() ? std::string("--") : m_num_text;
    std::string t = num + " " + (unit ? unit : "");
    lv_label_set_text(lbl, t.c_str());
}

void Wizard::numericInputText(const std::string &text)
{
    for (char c : text) {
        if (c < '0' || c > '9') continue;
        if (m_num_fresh) { m_num_text.clear(); m_num_fresh = false; }
        if (m_num_text.size() < 6) m_num_text.push_back(c);
    }
    numericRefreshLabel();
}

void Wizard::numericBackspace()
{
    if (m_num_fresh) { m_num_text.clear(); m_num_fresh = false; }
    else if (!m_num_text.empty()) m_num_text.pop_back();
    numericRefreshLabel();
}

void Wizard::numericClear()
{
    m_num_text.clear();
    m_num_fresh = false;
    numericRefreshLabel();
}

void Wizard::startNumericEdit(int field)
{
    if (m_num_open || m_overlay_open) return;
    if (m_edit_ta) hideKeyboard();
    m_num_field = field;
    int cur = field == 0 ? m_esp : m_data;
    m_num_text = std::to_string(cur);
    m_num_fresh = true;
    m_num_open = true;
    m_osk_mode = "numeric";
    m_osk_retry_ms = lv_tick_get() + 120;
    updateOskLayout(true);
    oskShow("numeric");
    numericRefreshLabel();
    applyFocus();
}

void Wizard::confirmNumericEdit()
{
    if (!m_num_open) return;
    int minv, maxv; const char *unit = "";
    numRange(&minv, &maxv, &unit);
    int cur = m_num_field == 0 ? m_esp : m_data;
    int val = m_num_text.empty() ? cur : atoi(m_num_text.c_str());
    if (val < minv) val = minv;
    if (val > maxv) val = maxv;
    lv_obj_t *lbl = m_num_field == 0 ? m_esp_lbl : m_data_lbl;
    if (m_num_field == 0) m_esp = val;
    else m_data = val;
    if (lbl && lv_obj_is_valid(lbl)) {
        char b[64];
        snprintf(b, sizeof(b), "%d %s", val, unit ? unit : "");
        lv_label_set_text(lbl, b);
        int fi = focusIndexByObj(lv_obj_get_parent(lbl));
        if (fi >= 0) m_focus_idx = fi;
    }
    m_num_open = false;
    m_osk_mode.clear();
    updateOskLayout(false);
    oskHide();
    schedulePlan();
    applyFocus();
}

void Wizard::cancelNumericEdit()
{
    if (!m_num_open) return;
    lv_obj_t *lbl = m_num_field == 0 ? m_esp_lbl : m_data_lbl;
    int val = m_num_field == 0 ? m_esp : m_data;
    int minv, maxv; const char *unit = "";
    numRange(&minv, &maxv, &unit);
    if (lbl && lv_obj_is_valid(lbl)) {
        char b[64];
        snprintf(b, sizeof(b), "%d %s", val, unit ? unit : "");
        lv_label_set_text(lbl, b);
    }
    m_num_open = false;
    m_osk_mode.clear();
    updateOskLayout(false);
    oskHide();
    applyFocus();
}

std::string Wizard::oskSocketPath() const
{
    if (const char *env = getenv("ARMDECK_INSTALL_GUI_OSK_SOCKET")) {
        if (*env) return env;
    }
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    const char *wd = getenv("WAYLAND_DISPLAY");
    char safe[96] = "default";
    if (wd && *wd) {
        size_t j = 0;
        for (const char *p = wd; *p && j + 1 < sizeof(safe); p++)
            safe[j++] = (*p == '/' || *p == ' ') ? '_' : *p;
        safe[j] = 0;
    }
    char path[700];
    snprintf(path, sizeof(path), "%s/armdeck-osk/osk-%s.sock",
             runtime && *runtime ? runtime : "/tmp", safe);
    return path;
}

bool Wizard::oskEnsureConnected()
{
    if (m_osk_fd >= 0) return true;
    std::string path = oskSocketPath();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path.c_str());
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    m_osk_fd = fd;
    m_osk_attached = false;
    m_osk_buf.clear();
    return true;
}

bool Wizard::oskSend(const std::string &line)
{
    if (m_osk_fd < 0) return false;
    ssize_t n = send(m_osk_fd, line.c_str(), line.size(), MSG_NOSIGNAL);
    if (n != (ssize_t)line.size()) {
        oskClose();
        return false;
    }
    return true;
}

void Wizard::oskClose()
{
    if (m_osk_fd >= 0) close(m_osk_fd);
    m_osk_fd = -1;
    m_osk_attached = false;
    m_osk_visible = false;
    m_osk_buf.clear();
}

void Wizard::oskShow(const char *mode)
{
    if (!oskEnsureConnected()) { m_osk_visible = false; return; }
    std::string batch;
    if (!m_osk_attached) {
        batch += "attach\n";
        m_osk_attached = true;
    }
    std::string m = mode ? mode : "alpha";
    batch += m + "\n";
    batch += "show\n";
    if (!oskSend(batch)) {
        m_osk_visible = false;
        m_osk_attached = false;
        return;
    }
    m_osk_visible = true;
}

bool Wizard::oskVisibleFileState() const
{
    if (const char *env = getenv("ARMDECK_INSTALL_GUI_OSK_SOCKET")) {
        if (*env) return m_osk_visible;
    }
    std::string path = oskSocketPath();
    size_t dot = path.rfind('.');
    if (dot == std::string::npos) return m_osk_visible;
    path = path.substr(0, dot) + ".visible";
    FILE *f = fopen(path.c_str(), "r");
    if (!f) return m_osk_visible;
    char c = 0;
    if (fread(&c, 1, 1, f) != 1) c = 0;
    fclose(f);
    return c == '1';
}

void Wizard::oskHide()
{
    if (m_osk_fd >= 0 && m_osk_attached) oskSend("hide\n");
    m_osk_visible = false;
}

void Wizard::updateOskLayout(bool active)
{
    if (m_content && lv_obj_is_valid(m_content)) {
        if (active) {
            int osk_h = m_winH * 44 / 100;
            int avail = m_winH - osk_h - m_content_y - px(10);
            if (avail < px(90)) avail = px(90);
            lv_obj_set_height(m_content, avail);
        } else if (m_content_full_h > 0) {
            lv_obj_set_height(m_content, m_content_full_h);
        }
        lv_obj_update_layout(m_content);
        if (active) {
            lv_obj_t *target = nullptr;
            if (m_edit_ta && lv_obj_is_valid(m_edit_ta)) target = m_edit_ta;
            else if (m_num_open && m_focus_idx >= 0 && m_focus_idx < (int)m_focus.size())
                target = m_focus[m_focus_idx].obj;
            if (target && lv_obj_is_valid(target))
                lv_obj_scroll_to_view(target, LV_ANIM_OFF);
        }
    }
}

void Wizard::oskHandleLine(const std::string &line)
{
    if (m_overlay_open) return;
    if (line.rfind("TEXT ", 0) == 0) {
        std::string text = line.substr(5);
        if (m_num_open) {
            numericInputText(text);
        } else if (m_edit_ta && lv_obj_is_valid(m_edit_ta)) {
            lv_obj_t *ta = m_edit_ta;
            size_t cur = strlen(lv_textarea_get_text(ta));
            size_t add = text.size();
            if (m_edit_maxlen > 0 && cur + add > (size_t)m_edit_maxlen)
                add = (size_t)m_edit_maxlen > cur ? (size_t)m_edit_maxlen - cur : 0;
            if (add > 0) {
                std::string part = text.substr(0, add);
                lv_textarea_add_text(ta, part.c_str());
                lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST);
                textChangedObject(ta);
            }
        }
    } else if (line == "BACKSPACE") {
        if (m_num_open) numericBackspace();
        else if (m_edit_ta && lv_obj_is_valid(m_edit_ta)) {
            lv_textarea_delete_char(m_edit_ta);
            textChangedObject(m_edit_ta);
        }
    } else if (line == "CLEAR") {
        if (m_num_open) numericClear();
        else if (m_edit_ta && lv_obj_is_valid(m_edit_ta)) {
            lv_textarea_set_text(m_edit_ta, "");
            textChangedObject(m_edit_ta);
        }
    } else if (line == "ENTER") {
        if (m_num_open) confirmNumericEdit();
        else if (m_edit_ta) hideKeyboard();
    } else if (line == "CANCEL") {
        if (m_num_open) cancelNumericEdit();
        else if (m_edit_ta) hideKeyboard();
    }
}

void Wizard::oskPoll()
{
    if (m_osk_fd < 0) return;
    char buf[512];
    for (;;) {
        ssize_t n = read(m_osk_fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            oskClose();
            return;
        }
        if (n == 0) { oskClose(); return; }
        m_osk_buf.append(buf, (size_t)n);
        if (m_osk_buf.size() > 4096) m_osk_buf.erase(0, m_osk_buf.size() - 2048);
        size_t pos;
        while ((pos = m_osk_buf.find('\n')) != std::string::npos) {
            std::string line = m_osk_buf.substr(0, pos);
            m_osk_buf.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) oskHandleLine(line);
        }
    }
}

void Wizard::onKey(int key, const char *text)
{
    (void)text;
    if (m_num_open) {
        if (key == K_BACK) { cancelNumericEdit(); return; }
        if (key == K_OK) { confirmNumericEdit(); return; }
        if (key == K_BACKSPACE) { numericBackspace(); return; }
        return;
    }
    if (m_overlay_open) {
        if (key == K_BACK) { finishOverlay(-1); return; }
        if (key == K_UP || key == K_DOWN) {
            int n = (int)m_focus.size();
            if (n <= 0) return;
            int dir = key == K_DOWN ? 1 : -1;
            int start = m_focus_idx;
            for (int tries = 0; tries < n; tries++) {
                m_focus_idx = (m_focus_idx + dir + n) % n;
                if (m_focus[m_focus_idx].enabled) break;
                if (m_focus_idx == start) break;
            }
            applyFocus();
            return;
        }
        if (key == K_LEFT || key == K_RIGHT) {
            int n = (int)m_focus.size();
            if (n <= 0) return;
            int dir = key == K_RIGHT ? 1 : -1;
            m_focus_idx = (m_focus_idx + dir + n) % n;
            applyFocus();
            return;
        }
        if (key == K_OK) { activateIndex(m_focus_idx); return; }
        return;
    }
    if (m_edit_ta && lv_obj_is_valid(m_edit_ta)) {
        if (key == K_BACK) { hideKeyboard(); return; }
        if (key == K_OK) { hideKeyboard(); return; }
        if (key == K_BACKSPACE) {
            lv_textarea_delete_char(m_edit_ta);
            return;
        }
        if (key == K_LEFT || key == K_RIGHT || key == K_UP || key == K_DOWN) return;
    }
    if (m_page == PageWelcome && (key == K_UP || key == K_DOWN)) {
        if (m_welcome_page && lv_obj_is_valid(m_welcome_page))
            lv_obj_scroll_by(m_welcome_page, 0, (key == K_DOWN ? px(90) : -px(90)), LV_ANIM_ON);
        return;
    }
    if (m_page == PageInstall && m_done) {
        if (key == K_BACK) { if (m_quit) m_quit(); return; }
        if (key == K_LEFT || key == K_RIGHT || key == K_UP || key == K_DOWN) {
            int n = (int)m_focus.size();
            if (n <= 0) return;
            int dir = (key == K_RIGHT || key == K_DOWN) ? 1 : -1;
            m_focus_idx = (m_focus_idx + dir + n) % n;
            applyFocus();
            return;
        }
        if (key == K_OK) { activateIndex(m_focus_idx); return; }
        return;
    }
    if (m_page == PageConfirm) {
        if (key == K_BACK) { doBack(); return; }
        if (key == K_OK) {
            std::string want = m_serial;
            bool valid = !m_confirm_text.empty() &&
                         (m_confirm_text == want || m_confirm_text == "ERASE");
            if (!valid && m_confirm_ta) startEdit(m_confirm_ta);
            else doNext();
            return;
        }
        return;
    }
    if (m_page == PageSizes) {
        if (key == K_BACK) { doBack(); return; }
        if (key == K_UP || key == K_DOWN) {
            int n = (int)m_focus.size();
            if (n <= 0) return;
            int dir = key == K_DOWN ? 1 : -1;
            int start = m_focus_idx;
            for (int tries = 0; tries < n; tries++) {
                m_focus_idx = (m_focus_idx + dir + n) % n;
                if (m_focus[m_focus_idx].enabled) break;
                if (m_focus_idx == start) break;
            }
            applyFocus();
            return;
        }
        if (key == K_LEFT || key == K_RIGHT) {
            int dir = key == K_RIGHT ? 1 : -1;
            if (m_focus_idx >= 0 && m_focus_idx < (int)m_focus.size() &&
                m_focus[m_focus_idx].kind == FKind::Spin)
                adjustIndex(m_focus_idx, dir);
            return;
        }
        if (key == K_OK) {
            if (m_focus_idx >= 0 && m_focus_idx < (int)m_focus.size() && m_focus[m_focus_idx].enabled) {
                FocusItem &it = m_focus[m_focus_idx];
                if (it.kind == FKind::Spin) {
                    int field = spinFieldByObj(it.obj);
                    if (field >= 0) startNumericEdit(field);
                } else {
                    std::function<void()> cb = it.on_ok;
                    if (cb) cb();
                }
            }
            return;
        }
        return;
    }
    if (m_page == PageAndroid) {
        if (key == K_BACK) { doBack(); return; }
        if (key == K_UP || key == K_DOWN) {
            int n = (int)m_focus.size();
            if (n <= 0) return;
            int dir = key == K_DOWN ? 1 : -1;
            int idx = m_focus_idx;
            for (int tries = 0; tries < n; tries++) {
                idx = (idx + dir + n) % n;
                lv_obj_t *o = m_focus[idx].obj;
                if (o == m_backBtn || o == m_nextBtn) continue;
                if (!m_focus[idx].enabled) continue;
                m_focus_idx = idx;
                applyFocus();
                return;
            }
            return;
        }
        if (key == K_OK) {
            if (m_focus_idx >= 0 && m_focus_idx < (int)m_focus.size() &&
                m_focus[m_focus_idx].enabled) {
                std::function<void()> cb = m_focus[m_focus_idx].on_ok;
                if (cb) cb();
            }
            return;
        }
        return;
    }
    if (m_page == PagePersonal) {
        if (key == K_BACK) { doBack(); return; }
        if (key == K_UP || key == K_DOWN) {
            int n = (int)m_focus.size();
            if (n <= 0) return;
            int dir = key == K_DOWN ? 1 : -1;
            int start = m_focus_idx;
            for (int tries = 0; tries < n; tries++) {
                m_focus_idx = (m_focus_idx + dir + n) % n;
                if (m_focus[m_focus_idx].enabled) break;
                if (m_focus_idx == start) break;
            }
            applyFocus();
            return;
        }
        if (key == K_LEFT || key == K_RIGHT) {
            int dir = key == K_RIGHT ? 1 : -1;
            if (m_focus_idx >= 0 && m_focus_idx < (int)m_focus.size()) {
                if (m_focus[m_focus_idx].kind == FKind::Row)
                    adjustPersonalRow(dir);
                else if (m_focus[m_focus_idx].kind == FKind::Spin)
                    adjustIndex(m_focus_idx, dir);
            }
            return;
        }
        if (key == K_OK) {
            if (m_focus_idx >= 0 && m_focus_idx < (int)m_focus.size() &&
                m_focus[m_focus_idx].enabled) {
                std::function<void()> cb = m_focus[m_focus_idx].on_ok;
                if (cb) cb();
            }
            return;
        }
        return;
    }
    if (key == K_BACK) { doBack(); return; }
    if (key == K_OK) { doNext(); return; }
    if (key == K_UP || key == K_DOWN) {
        int dir = key == K_DOWN ? 1 : -1;
        if (m_page == PageSizes) moveRowFocus(dir);
        else if (m_page == PageDisk) cycleDisk(dir);
        return;
    }
    if (key == K_LEFT || key == K_RIGHT) {
        int dir = key == K_RIGHT ? 1 : -1;
        if (m_page == PageDisk) {
            cycleDisk(dir);
        } else if (m_page == PageSizes) {
            if (m_focus_idx >= 0 && m_focus_idx < (int)m_focus.size() &&
                m_focus[m_focus_idx].kind == FKind::Spin)
                adjustIndex(m_focus_idx, dir);
        } else if (m_page == PagePersonal) {
            if (m_focus_idx >= 0 && m_focus_idx < (int)m_focus.size()) {
                if (m_focus[m_focus_idx].kind == FKind::Spin)
                    adjustIndex(m_focus_idx, dir);
                else if (m_focus[m_focus_idx].kind == FKind::Row)
                    adjustPersonalRow(dir);
            }
        }
        return;
    }
}

void Wizard::setPadFamily(PadFamily f)
{
    if (m_padFamily == f) return;
    m_padFamily = f;
    updateNav();
}

void Wizard::setControllerInfo(bool present, const std::string &name)
{
    if (m_pad_present == present && m_pad_name == name) return;
    m_pad_present = present;
    m_pad_name = name;
    if (!m_welcome_pad_lbl || !lv_obj_is_valid(m_welcome_pad_lbl)) return;
    std::string t = present && !name.empty()
        ? "已识别手柄：" + name
        : std::string("未检测到手柄，可使用触摸或键盘操作");
    lv_label_set_text(m_welcome_pad_lbl, t.c_str());
}

void Wizard::tick()
{
    checkRebootChild();
    oskPoll();
    if (!m_osk_mode.empty() && (!m_osk_visible || !oskVisibleFileState())) {
        uint32_t now = lv_tick_get();
        if (m_osk_retry_ms == 0 || (int32_t)(now - m_osk_retry_ms) >= 0) {
            m_osk_retry_ms = now + 150;
            oskShow(m_osk_mode.c_str());
        }
    }
    while (!m_pending.empty()) {
        auto fn = std::move(m_pending.front());
        m_pending.erase(m_pending.begin());
        if (fn) fn();
    }
    m_cli.poll();
    if (m_plan_pending && m_page == PageSizes && (int32_t)(lv_tick_get() - m_plan_due) >= 0) {
        m_plan_pending = false;
        refreshPlan();
        if (m_page == PageSizes) updateNav();
    }
    if (m_progress_fill && m_progress && lv_obj_is_valid(m_progress)) {
        int tw = lv_obj_get_width(m_progress);
        int want = tw * m_progress_val / 100;
        if (want < 1) want = 1;
        lv_obj_set_width(m_progress_fill, want);
    }
}
