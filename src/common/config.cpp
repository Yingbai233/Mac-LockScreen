#include "common/config.h"
#include "common/i18n.h"
#include "common/util.h"
#include <algorithm>
#include <vector>

std::wstring GetExeDir() { return GetExeDirOf(nullptr); }

std::wstring GetExePath() {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, _countof(buf));
    return std::wstring(buf, n);
}

std::wstring GetConfigPath() { return PathJoin(GetExeDir(), L"config.ini"); }

// Material tuning files live together in a data subfolder, not beside the executables.
static std::wstring GlassConfigPathFor(const std::wstring& configPath, const wchar_t* name) {
    size_t sl = configPath.find_last_of(L"\\/");
    const std::wstring root = (sl == std::wstring::npos ? std::wstring() : configPath.substr(0, sl + 1));
    return root + L"data\\" + name;
}

std::wstring GetDataDir() {
    wchar_t pd[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    std::wstring dir = (n > 0 ? std::wstring(pd) : L"C:\\ProgramData") + L"\\MacLockScreen";
    CreateDirRecursive(dir);
    return dir;
}

bool IsZh(const Config& c) {
    int lang = LanguageOf(c);
    return lang == LANG_ZH_CN || lang == LANG_ZH_TW;
}

std::wstring Tr(const Config& c, const wchar_t* zh, const wchar_t* en) { return I18n(c, zh, en); }

static bool ParseBool(const std::wstring& v, bool def) {
    std::wstring s = ToLower(Trim(v));
    if (s == L"1" || s == L"true" || s == L"yes" || s == L"on") return true;
    if (s == L"0" || s == L"false" || s == L"no" || s == L"off") return false;
    return def;
}

static int ParseInt(const std::wstring& v, int def, int lo, int hi) {
    wchar_t* end = nullptr;
    long n = wcstol(v.c_str(), &end, 10);
    if (end == v.c_str()) return def;
    if (n < lo) n = lo;
    if (n > hi) n = hi;
    return (int)n;
}

static double ParseDouble(const std::wstring& v, double def, double lo, double hi) {
    wchar_t* end = nullptr;
    double d = wcstod(v.c_str(), &end);
    if (end == v.c_str()) return def;
    if (d < lo) d = lo;
    if (d > hi) d = hi;
    return d;
}

Config Config::Load(const std::wstring& path) {
    Config c;
    std::wstring text;
    if (!TextFileReadW(path, text)) return c;

    // 液态玻璃高级细参数放在 data\LiquidGlass.ini（不列入 config.ini）。这里把两份文本拼在
    // 一起按同一套 key 解析：config.ini 里已经没有 glass_* / fg_* / fgd_*，互不冲突。
    // 旧版根目录文件只作为兼容回退，下一次保存会写到 data 子目录。
    {
        std::wstring gpath = GlassConfigPathFor(path, L"LiquidGlass.ini");
        if (GetFileAttributesW(gpath.c_str()) == INVALID_FILE_ATTRIBUTES) {
            size_t sl = path.find_last_of(L"\\/");
            gpath = (sl == std::wstring::npos ? std::wstring() : path.substr(0, sl + 1)) + L"LiquidGlass.ini";
        }
        std::wstring gtext;
        if (TextFileReadW(gpath, gtext)) text += L"\n" + gtext;
    }

    std::wstring section;
    bool hasFg = false;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t eol = text.find(L'\n', pos);
        std::wstring line = text.substr(pos, eol == std::wstring::npos ? std::wstring::npos : eol - pos);
        if (eol == std::wstring::npos) pos = text.size() + 1; else pos = eol + 1;
        line = Trim(line);
        if (line.empty() || line[0] == L';' || line[0] == L'#') continue;
        if (line.front() == L'[' && line.back() == L']') {
            section = ToLower(Trim(line.substr(1, line.size() - 2)));
            continue;
        }
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring key = ToLower(Trim(line.substr(0, eq)));
        std::wstring val = Trim(line.substr(eq + 1));
        if (val.size() >= 2 && ((val.front() == L'"' && val.back() == L'"') || (val.front() == L'\'' && val.back() == L'\'')))
            val = val.substr(1, val.size() - 2);

        if (section == L"general") {
            if (key == L"language") c.language = val;
            else if (key == L"show_date") c.show_date = ParseBool(val, c.show_date);
            else if (key == L"show_time") c.show_time = ParseBool(val, c.show_time);
            else if (key == L"time_24h") c.time_24h = ParseBool(val, c.time_24h);
            else if (key == L"show_seconds") c.show_seconds = ParseBool(val, c.show_seconds);
            else if (key == L"show_avatar") c.show_avatar = ParseBool(val, c.show_avatar);
            else if (key == L"show_user") c.show_user = ParseBool(val, c.show_user);
            else if (key == L"show_power") c.show_power = ParseBool(val, c.show_power);
            else if (key == L"hint") c.hint = val;
            else if (key == L"wrong_text") c.wrong_text = val;
            else if (key == L"date_format") c.date_format = val;
            else if (key == L"user") c.user = val;
            else if (key == L"avatar") c.avatar = ExpandEnv(val);
        } else if (section == L"background") {
            if (key == L"mode") {
                std::wstring m = ToLower(val);
                if (m == L"system" || m == L"image" || m == L"we" || m == L"color") c.bg_mode = m;
            } else if (key == L"image") c.image_path = ExpandEnv(val);
            else if (key == L"color") c.color = val;
            else if (key == L"blur") c.blur = ParseInt(val, c.blur, 0, 120);
            else if (key == L"dim") c.dim = ParseInt(val, c.dim, 0, 85);
            else if (key == L"we_dynamic") c.we_dynamic = ParseBool(val, c.we_dynamic);
            else if (key == L"we_blur") c.we_blur = ParseBool(val, c.we_blur);
            else if (key == L"we_dir") c.we_dir = ExpandEnv(val);
            else if (key == L"we_item") c.we_item = ExpandEnv(val);
            else if (key == L"wp_fps") c.wp_fps = ParseInt(val, c.wp_fps, 5, 120);
            else if (key == L"wp_res") c.wp_res = ParseInt(val, c.wp_res, 0, 4320);
            else if (key == L"wp_fill") c.wp_fill = ParseInt(val, c.wp_fill, 0, 1);
        } else if (section == L"appearance") {
            if (key == L"clock_scale") c.clock_scale = ParseDouble(val, c.clock_scale, 0.6, 1.6);
            else if (key == L"clock_glass") c.clock_glass = ParseBool(val, c.clock_glass);
            else if (key == L"ui_theme") c.ui_theme = ParseInt(val, c.ui_theme, 0, 2);
            else if (key == L"theme_clock") c.theme_clock = ParseInt(val, c.theme_clock, 0, 1);
            else if (key == L"theme_icon") c.theme_icon = ParseInt(val, c.theme_icon, 0, 1);
            else if (key == L"theme_field") c.theme_field = ParseInt(val, c.theme_field, 0, 1);
            else if (key == L"theme_text") c.theme_text = ParseInt(val, c.theme_text, 0, 1);
            else if (key == L"auto_invert") { /* forced on: colours always auto-invert */ }
            else if (key == L"glass_blur") c.glass_blur = ParseInt(val, c.glass_blur, 0, 40);
            else if (key == L"glass_refract") c.glass_refract = ParseInt(val, c.glass_refract, 0, 100);
            else if (key == L"glass_bend") c.glass_bend = ParseInt(val, c.glass_bend, 0, 80);
            else if (key == L"glass_dispersion") c.glass_dispersion = ParseInt(val, c.glass_dispersion, 0, 100);
    else if (key == L"glass_height") c.glass_height = ParseInt(val, c.glass_height, 0, 24);
    else if (key == L"glass_edge") c.glass_edge = ParseInt(val, c.glass_edge, 0, 60);
    else if (key == L"glass_rim") c.glass_rim = ParseInt(val, c.glass_rim, 0, 80);
            else if (key == L"glass_tint") c.glass_tint = ParseInt(val, c.glass_tint, 0, 60);
            else if (key == L"glass_tint_dark") c.glass_tint_dark = ParseInt(val, c.glass_tint_dark, 0, 60);
            else if (key == L"glass_lift") c.glass_lift = ParseInt(val, c.glass_lift, 0, 400);
            else if (key == L"glass_dark") c.glass_dark = ParseInt(val, c.glass_dark, 0, 100);
            else if (key == L"glass_bias") c.glass_bias = ParseInt(val, c.glass_bias, 0, 30);
            else if (key == L"glass_rim_light") c.glass_rim_light = ParseInt(val, c.glass_rim_light, 0, 300);
            else if (key == L"glass_rim_base") c.glass_rim_base = ParseInt(val, c.glass_rim_base, 0, 100);
            else if (key == L"glass_rim_spec") c.glass_rim_spec = ParseInt(val, c.glass_rim_spec, 0, 300);
            else if (key == L"glass_rim_dark") c.glass_rim_dark = ParseInt(val, c.glass_rim_dark, 0, 100);
            else if (key == L"glass_glare") c.glass_glare = ParseInt(val, c.glass_glare, 0, 50);
            else if (key == L"glass_top") c.glass_top = ParseInt(val, c.glass_top, 0, 50);
            else if (key == L"glass_refresh_ms") c.glass_refresh_ms = ParseInt(val, c.glass_refresh_ms, 0, 500);
            else if (key == L"fg_blur") { c.fg_blur = ParseInt(val, c.fg_blur, 0, 40); hasFg = true; }
            else if (key == L"fg_refract") { c.fg_refract = ParseInt(val, c.fg_refract, 0, 100); hasFg = true; }
            else if (key == L"fg_bend") { c.fg_bend = ParseInt(val, c.fg_bend, 0, 80); hasFg = true; }
            else if (key == L"fg_dispersion") { c.fg_dispersion = ParseInt(val, c.fg_dispersion, 0, 100); hasFg = true; }
            else if (key == L"fg_height") { c.fg_height = ParseInt(val, c.fg_height, 0, 24); hasFg = true; }
            else if (key == L"fg_rim") { c.fg_rim = ParseInt(val, c.fg_rim, 0, 80); hasFg = true; }
            else if (key == L"fg_tint") { c.fg_tint = ParseInt(val, c.fg_tint, 0, 60); hasFg = true; }
            else if (key == L"fg_tint_dark") { c.fg_tint_dark = ParseInt(val, c.fg_tint_dark, 0, 60); hasFg = true; }
            else if (key == L"fg_lift") { c.fg_lift = ParseInt(val, c.fg_lift, 0, 400); hasFg = true; }
            else if (key == L"fg_bias") { c.fg_bias = ParseInt(val, c.fg_bias, 0, 30); hasFg = true; }
            else if (key == L"fg_dark") { c.fg_dark = ParseInt(val, c.fg_dark, 0, 100); hasFg = true; }
            else if (key == L"fg_rim_light") { c.fg_rim_light = ParseInt(val, c.fg_rim_light, 0, 300); hasFg = true; }
            else if (key == L"fg_rim_base") { c.fg_rim_base = ParseInt(val, c.fg_rim_base, 0, 100); hasFg = true; }
            else if (key == L"fg_rim_spec") { c.fg_rim_spec = ParseInt(val, c.fg_rim_spec, 0, 300); hasFg = true; }
            else if (key == L"fg_rim_dark") { c.fg_rim_dark = ParseInt(val, c.fg_rim_dark, 0, 100); hasFg = true; }
            else if (key == L"fg_glare") { c.fg_glare = ParseInt(val, c.fg_glare, 0, 50); hasFg = true; }
            else if (key == L"fg_top") { c.fg_top = ParseInt(val, c.fg_top, 0, 50); hasFg = true; }
        else if (key == L"fg_edge") c.fg_edge = ParseInt(val, c.fg_edge, 0, 60);
        else if (key == L"sg_blur") c.sg_blur = ParseInt(val, c.sg_blur, 0, 40);
        else if (key == L"sg_refract") c.sg_refract = ParseInt(val, c.sg_refract, 0, 100);
        else if (key == L"sg_bend") c.sg_bend = ParseInt(val, c.sg_bend, 0, 80);
        else if (key == L"sg_dispersion") c.sg_dispersion = ParseInt(val, c.sg_dispersion, 0, 100);
        else if (key == L"sg_height") c.sg_height = ParseInt(val, c.sg_height, 0, 24);
        else if (key == L"sg_edge") c.sg_edge = ParseInt(val, c.sg_edge, 0, 60);
        else if (key == L"sg_tint") c.sg_tint = ParseInt(val, c.sg_tint, 0, 60);
        else if (key == L"sg_tint_dark") c.sg_tint_dark = ParseInt(val, c.sg_tint_dark, 0, 60);
        else if (key == L"sg_lift") c.sg_lift = ParseInt(val, c.sg_lift, 0, 400);
        else if (key == L"sg_bias") c.sg_bias = ParseInt(val, c.sg_bias, 0, 30);
        else if (key == L"sg_rim_light") c.sg_rim_light = ParseInt(val, c.sg_rim_light, 0, 300);
        else if (key == L"sg_glare") c.sg_glare = ParseInt(val, c.sg_glare, 0, 50);
        else if (key == L"sg_top") c.sg_top = ParseInt(val, c.sg_top, 0, 50);
        else if (key == L"fgd_dim") c.fgd_dim = ParseInt(val, c.fgd_dim, 0, 100);
        else if (key == L"fgd_rim") c.fgd_rim = ParseInt(val, c.fgd_rim, 0, 300);
        else if (key == L"fgd_rim_soft") c.fgd_rim_soft = ParseInt(val, c.fgd_rim_soft, 20, 600);
        else if (key == L"fgd_rim_sat") c.fgd_rim_sat = ParseInt(val, c.fgd_rim_sat, 0, 600);
            else if (key == L"clock_font") c.clock_font = val;
            else if (key == L"text_font") c.text_font = val;
        } else if (section == L"advanced") {
            if (key == L"log") c.log = ParseBool(val, c.log);
    else if (key == L"tune_enabled") c.tune_enabled = ParseBool(val, c.tune_enabled);
    else if (key == L"sg_geo") c.sg_geo = ParseBool(val, c.sg_geo);
        }
    }
    (void)hasFg;   // 输入框材质已有自己的默认值（= 调好的成品参数），不再继承时钟玻璃
    return c;
}

static std::wstring LiquidGlassPathFor(const std::wstring& configPath) {
    return GlassConfigPathFor(configPath, L"LiquidGlass.ini");
}

bool Config::Save(const std::wstring& path) const {
    auto b = [](bool v) { return v ? L"1" : L"0"; };
    std::wstring s;
    s += L"; Mac-LockScreen 配置文件 (UTF-8)\r\n";
    s += L"; 可直接编辑，也可用 MacLockScreenConfig.exe 图形化修改。\r\n";
    s += L"; 液态玻璃的细参数（时钟/输入框玻璃的折射、模糊、边缘光等）不在本文件里，见 data\\LiquidGlass.ini。\r\n\r\n";
    s += L"[general]\r\n";
    s += L"; 语言: auto | zh-CN | en-US\r\n";
    s += L"language=" + language + L"\r\n";
    s += L"; 界面元素开关与文案\r\n";
    s += L"show_date=" + std::wstring(b(show_date)) + L"\r\n";
    s += L"show_time=" + std::wstring(b(show_time)) + L"\r\n";
    s += L"time_24h=" + std::wstring(b(time_24h)) + L"\r\n";
    s += L"show_seconds=" + std::wstring(b(show_seconds)) + L"\r\n";
    s += L"show_avatar=" + std::wstring(b(show_avatar)) + L"\r\n";
    s += L"show_user=" + std::wstring(b(show_user)) + L"\r\n";
    s += L"show_power=" + std::wstring(b(show_power)) + L"\r\n";
    s += L"hint=" + hint + L"\r\n";
    s += L"wrong_text=" + wrong_text + L"\r\n";
    s += L"; 自定义日期格式（.NET 风格，如 yyyy年M月d日 dddd），留空自动\r\n";
    s += L"date_format=" + date_format + L"\r\n\r\n";
    s += L"; 显示的用户名（留空=当前登录用户）与头像图片（留空=Windows 账户头像）\r\n";
    s += L"user=" + user + L"\r\n";
    s += L"avatar=" + avatar + L"\r\n\r\n";
    s += L"[background]\r\n";
    s += L"; 壁纸模式: system(跟随系统壁纸) | image(指定图片) | we(Wallpaper Engine) | color(纯色)\r\n";
    s += L"mode=" + bg_mode + L"\r\n";
    s += L"image=" + image_path + L"\r\n";
    s += L"color=" + color + L"\r\n";
    s += L"; 高斯模糊强度 0-120（0 为关闭）\r\n";
    s += L"blur=" + std::to_wstring(blur) + L"\r\n";
    s += L"; 压暗程度 0-85 (%)\r\n";
    s += L"dim=" + std::to_wstring(dim) + L"\r\n";
    s += L"; Wallpaper Engine：动态帧 / 是否模糊 / WE 安装目录（留空自动查找）\r\n";
    s += L"we_dynamic=" + std::wstring(b(we_dynamic)) + L"\r\n";
    s += L"we_blur=" + std::wstring(b(we_blur)) + L"\r\n";
    s += L"we_dir=" + we_dir + L"\r\n";
    s += L"; 在设置页「背景」里选定的 WE 壁纸目录；留空 = 跟随 Wallpaper Engine 当前选中的壁纸（会自动刷新）\r\n";
    s += L"we_item=" + we_item + L"\r\n\r\n";
    s += L"; 动态壁纸（视频 / Wallpaper Engine Scene）帧率 5-120\r\n";
    s += L"wp_fps=" + std::to_wstring(wp_fps) + L"\r\n";
    s += L"; 动态壁纸渲染分辨率（= 渲染高度像素，0 = 自动/屏幕原生；可选 4320/2160/1440/1080/720/480/360），高于屏幕时按屏幕\r\n";
    s += L"wp_res=" + std::to_wstring(wp_res) + L"\r\n";
    s += L"; 动态壁纸填充：0 = 自动调整填满屏幕四边，1 = 保持原大小（1:1 像素，居中）\r\n";
    s += L"wp_fill=" + std::to_wstring(wp_fill) + L"\r\n\r\n";
    s += L"[appearance]\r\n";
    s += L"; 时钟整体缩放 0.6-1.6\r\n";
    wchar_t cs[32];
    swprintf_s(cs, L"%.2f", clock_scale);
    s += L"clock_scale=" + std::wstring(cs) + L"\r\n";
    s += L"; 液态玻璃时钟（macOS 26 风格：背景折射/色散/边缘高光），1=开 0=关\r\n";
    s += L"clock_glass=" + std::wstring(b(clock_glass)) + L"\r\n";
    s += L"; 文字/图标/玻璃时钟的墨色深浅：0=跟随壁纸亮度自动，1=浅色壁纸(深色墨)，2=深色壁纸(浅色墨)\r\n";
    s += L"ui_theme=" + std::to_wstring(ui_theme) + L"\r\n";
    s += L"; 颜色模式（不再自动反色）：0=浅色，1=深色；时间/图标/输入框/文字分别设置\r\n";
    s += L"theme_clock=" + std::to_wstring(theme_clock) + L"\r\n";
    s += L"theme_icon=" + std::to_wstring(theme_icon) + L"\r\n";
    s += L"theme_field=" + std::to_wstring(theme_field) + L"\r\n";
    s += L"theme_text=" + std::to_wstring(theme_text) + L"\r\n";
    s += L"; 自动反色（按壁纸亮度自动选深浅，开启时上面的四项颜色模式被忽略）\r\n";
    s += L"auto_invert=" + std::wstring(b(auto_invert)) + L"\r\n";
    s += L"; 锁屏字体（需为系统已安装的字体族名，留空=自动）。clock_font 用于时间/头像字母，text_font 用于日期/用户名/输入框提示等\r\n";
    s += L"clock_font=" + clock_font + L"\r\n";
    s += L"text_font=" + text_font + L"\r\n\r\n";
    s += L"[advanced]\r\n";
    s += L"; 是否写入 %ProgramData%\\MacLockScreen\\logs 日志\r\n";
    s += L"log=" + std::wstring(b(log)) + L"\r\n";
    s += L"; 临时参数调试：1 = 在锁屏右上角显示调参图标（可实时调液态玻璃细参数并写入 data\\LiquidGlass.ini）；默认 0 关闭\r\n";
    s += L"tune_enabled=" + std::wstring(b(tune_enabled)) + L"\r\n";
    s += L"sg_geo=" + std::wstring(b(sg_geo)) + L"\r\n";

    // ---- 液态玻璃细参数（高级内部配置）：放在同目录 LiquidGlass.ini ----------------
    std::wstring gs;
    gs += L"; Mac-LockScreen 液态玻璃高级参数 (UTF-8)\r\n";
    gs += L"; 这是高级内部配置文件，普通用户不需要修改：设置界面只提供「边缘折射宽度」等少数常用项。\r\n";
    gs += L"; 如需微调：设置 → 高级 → 打开「临时参数调试」，锁屏右上角会出现调参图标，改动实时生效并写回本文件。\r\n";
    gs += L"[appearance]\r\n";
    gs += L"; ---- 液态玻璃时钟 / 日期 ----\r\n";
    gs += L"; 玻璃内壁纸的霜化模糊 sigma(px)\r\n";
    gs += L"glass_blur=" + std::to_wstring(glass_blur) + L"\r\n";
    gs += L"; 折射强度（边缘环/高度场梯度 → 像素位移倍率）\r\n";
    gs += L"glass_refract=" + std::to_wstring(glass_refract) + L"\r\n";
    gs += L"; 最大折射位移(px)\r\n";
    gs += L"glass_bend=" + std::to_wstring(glass_bend) + L"\r\n";
    gs += L"; 色散 ±%（红通道多折、蓝通道少折）\r\n";
    gs += L"glass_dispersion=" + std::to_wstring(glass_dispersion) + L"\r\n";
    gs += L"; 高度场模糊 sigma(px)：旧的高度场模型的边缘圆润度\r\n";
    gs += L"glass_height=" + std::to_wstring(glass_height) + L"\r\n";
    gs += L"; 边缘折射宽度(px)：字形每条边一圈折射带，向内柔和过渡成普通模糊；0=关闭（旧的平滑高度场折射）\r\n";
    gs += L"glass_edge=" + std::to_wstring(glass_edge) + L"\r\n";
    gs += L"; 边缘光环模糊(0.1px)：越小光环越细越锐\r\n";
    gs += L"glass_rim=" + std::to_wstring(glass_rim) + L"\r\n";
    gs += L"; 奶白底色(%) 与暗壁纸额外加白(%)\r\n";
    gs += L"glass_tint=" + std::to_wstring(glass_tint) + L"\r\n";
    gs += L"glass_tint_dark=" + std::to_wstring(glass_tint_dark) + L"\r\n";
    gs += L"; 折射壁纸提亮倍率(%) 与偏置(%)\r\n";
    gs += L"glass_lift=" + std::to_wstring(glass_lift) + L"\r\n";
    gs += L"glass_dark=" + std::to_wstring(glass_dark) + L"\r\n";
    gs += L"glass_bias=" + std::to_wstring(glass_bias) + L"\r\n";
    gs += L"; 边缘光：总强度 / 受光面基础 / 受光面镜面 / 背光面阴影 (%)（20/80/22 为原始比例）\r\n";
    gs += L"glass_rim_light=" + std::to_wstring(glass_rim_light) + L"\r\n";
    gs += L"glass_rim_base=" + std::to_wstring(glass_rim_base) + L"\r\n";
    gs += L"glass_rim_spec=" + std::to_wstring(glass_rim_spec) + L"\r\n";
    gs += L"glass_rim_dark=" + std::to_wstring(glass_rim_dark) + L"\r\n";
    gs += L"; 斜向高光带(%) 与顶部受光渐变(%)\r\n";
    gs += L"glass_glare=" + std::to_wstring(glass_glare) + L"\r\n";
    gs += L"glass_top=" + std::to_wstring(glass_top) + L"\r\n";
    gs += L"; 动态壁纸下液态玻璃重新烘焙的最短间隔(ms)：越小实时刷新越快，0=每帧都重新烘焙\r\n";
    gs += L"glass_refresh_ms=" + std::to_wstring(glass_refresh_ms) + L"\r\n\r\n";
    gs += L"; ---- 输入框液态玻璃材质（独立于时钟玻璃）----\r\n";
    gs += L"fg_blur=" + std::to_wstring(fg_blur) + L"\r\n";
    gs += L"fg_refract=" + std::to_wstring(fg_refract) + L"\r\n";
    gs += L"fg_bend=" + std::to_wstring(fg_bend) + L"\r\n";
    gs += L"fg_dispersion=" + std::to_wstring(fg_dispersion) + L"\r\n";
    gs += L"fg_height=" + std::to_wstring(fg_height) + L"\r\n";
    gs += L"fg_rim=" + std::to_wstring(fg_rim) + L"\r\n";
    gs += L"fg_tint=" + std::to_wstring(fg_tint) + L"\r\n";
    gs += L"fg_tint_dark=" + std::to_wstring(fg_tint_dark) + L"\r\n";
    gs += L"fg_lift=" + std::to_wstring(fg_lift) + L"\r\n";
    gs += L"fg_bias=" + std::to_wstring(fg_bias) + L"\r\n";
    gs += L"fg_dark=" + std::to_wstring(fg_dark) + L"\r\n";
    gs += L"fg_rim_light=" + std::to_wstring(fg_rim_light) + L"\r\n";
    gs += L"fg_rim_base=" + std::to_wstring(fg_rim_base) + L"\r\n";
    gs += L"fg_rim_spec=" + std::to_wstring(fg_rim_spec) + L"\r\n";
    gs += L"fg_rim_dark=" + std::to_wstring(fg_rim_dark) + L"\r\n";
    gs += L"fg_glare=" + std::to_wstring(fg_glare) + L"\r\n";
    gs += L"fg_top=" + std::to_wstring(fg_top) + L"\r\n";
    gs += L"; 输入框边缘折射宽度(px)：与时钟 glass_edge 同一套模型；0=旧的高度场(bevel = fg_height*2.5)\r\n";
    gs += L"fg_edge=" + std::to_wstring(fg_edge) + L"\r\n";
    gs += L"; ---- 设置窗口搜索框的浅色液态玻璃（独立材质，仅搜索框使用）----\r\n";
    gs += L"sg_blur=" + std::to_wstring(sg_blur) + L"\r\n";
    gs += L"sg_refract=" + std::to_wstring(sg_refract) + L"\r\n";
    gs += L"sg_bend=" + std::to_wstring(sg_bend) + L"\r\n";
    gs += L"sg_dispersion=" + std::to_wstring(sg_dispersion) + L"\r\n";
    gs += L"sg_height=" + std::to_wstring(sg_height) + L"\r\n";
    gs += L"sg_edge=" + std::to_wstring(sg_edge) + L"\r\n";
    gs += L"sg_tint=" + std::to_wstring(sg_tint) + L"\r\n";
    gs += L"sg_tint_dark=" + std::to_wstring(sg_tint_dark) + L"\r\n";
    gs += L"sg_lift=" + std::to_wstring(sg_lift) + L"\r\n";
    gs += L"sg_bias=" + std::to_wstring(sg_bias) + L"\r\n";
    gs += L"sg_rim_light=" + std::to_wstring(sg_rim_light) + L"\r\n";
    gs += L"sg_glare=" + std::to_wstring(sg_glare) + L"\r\n";
    gs += L"sg_top=" + std::to_wstring(sg_top) + L"\r\n";
    gs += L"; ---- 深色输入框玻璃（自动优先暗色 / theme_field=1）：通透烟熏玻璃 + 背景色柔光边 ----\r\n";
    gs += L"; fgd_dim: 压暗程度 %（实际亮度乘子 = 1 - fgd_dim/100；0=不压暗最通透）\r\n";
    gs += L"fgd_dim=" + std::to_wstring(fgd_dim) + L"\r\n";
    gs += L"; fgd_rim: 边缘亮色强度 %\r\n";
    gs += L"fgd_rim=" + std::to_wstring(fgd_rim) + L"\r\n";
    gs += L"; fgd_rim_soft: 边缘亮色宽度 %（100 = 1.6px 细线，越大越柔）\r\n";
    gs += L"fgd_rim_soft=" + std::to_wstring(fgd_rim_soft) + L"\r\n";
    gs += L"; fgd_rim_sat: 边缘亮色饱和度 %（100 = 原背景色）\r\n";
    gs += L"fgd_rim_sat=" + std::to_wstring(fgd_rim_sat) + L"\r\n";

    // write to temp then replace (keeps old file if something goes wrong)
    std::wstring tmp = path + L".tmp";
    if (!TextFileWriteUtf8(tmp, s)) return false;
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    // 液态玻璃细参数文件：保存在 data 子目录，并设为隐藏。
    std::wstring gpath = LiquidGlassPathFor(path);
    size_t slash = gpath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) CreateDirRecursive(gpath.substr(0, slash));
    std::wstring gtmp = gpath + L".tmp";
    if (TextFileWriteUtf8(gtmp, gs) &&
        MoveFileExW(gtmp.c_str(), gpath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        SetFileAttributesW(gpath.c_str(), FILE_ATTRIBUTE_HIDDEN);
    } else {
        DeleteFileW(gtmp.c_str());
    }
    return true;
}
