#pragma once

#include <string>

// 所有配置项（config.ini，UTF-8，分节）。默认值与 README 的配置表一致。
// 液态玻璃的细参数（glass_* / fg_* / fgd_*）默认值 = 2026-12-27 调好的成品质感，保存在 data\LiquidGlass.ini 中。
struct Config {
    // ---- [general] ----
    std::wstring language = L"auto";           // auto | zh-CN | zh-TW | en-US | ja-JP | ru-RU | de-DE | fr-FR
    bool show_date = true;
    bool show_time = true;
    bool time_24h = true;
    bool show_seconds = false;
    bool show_avatar = true;
    bool show_user = false;
    bool show_power = true;
    std::wstring hint = L"输入密码";
    std::wstring wrong_text = L"密码错误，请重试";
    std::wstring date_format;                  // .NET 风格，空=自动
    std::wstring user;                         // 空=当前登录用户
    std::wstring avatar;                       // 空=Windows 账户头像

    // ---- [background] ----
    std::wstring bg_mode = L"system";          // system | image | we | color
    std::wstring image_path;
    std::wstring color = L"#1E2430";
    int blur = 48;                             // 0-120
    int dim = 22;                              // 0-85
    bool we_dynamic = true;
    bool we_blur = true;
    std::wstring we_dir;
    std::wstring we_item;                      // 选定的 WE 壁纸目录；空=跟随 WE 当前选择
    int wp_fps = 30;                           // 动态壁纸帧率 5-120
    int wp_res = 0;                            // 0=自动（窗口大小），或渲染高度像素 2160/1440/1080/720/480/360
    int wp_fill = 0;                           // 0=填满屏幕（cover），1=保持原大小 1:1 居中

    // ---- [appearance] ----
    double clock_scale = 1.0;                  // 0.6-1.6
    bool clock_glass = true;                   // 液态玻璃时钟
    int ui_theme = 0;                          // （旧）已弃用：颜色改为下面四项分别设置
    int theme_clock = 0;                       // 时间颜色模式：0=浅色（浅色玻璃/白字）, 1=深色（深色玻璃/深墨）
    int theme_icon = 0;                        // 图标颜色模式：0=浅色, 1=深色
    int theme_field = 1;                       // 输入框颜色模式：0=浅色玻璃, 1=深色玻璃（默认）
    int theme_text = 0;                        // 文字（日期/提示/用户名/进度条等）颜色模式：0=浅色, 1=深色
    bool auto_invert = true;                   // 自动反色：按壁纸亮度自动选深浅（开启时忽略 theme_* 四项）

    // 液态玻璃（时钟 / 日期）材质。标为固定的项为内部常量，不读取也不写入 LiquidGlass.ini。
    int glass_blur = 3;                        // 背景模糊 sigma(px)
    int glass_refract = 88;                    // 折射强度
    int glass_bend = 19;                       // 最大折射位移(px)
    int glass_dispersion = 0;                  // 色散 ±%
    int glass_height = 5;                      // 固定：高度场模糊 sigma(px)
    int glass_edge = 6;                        // 液态玻璃边缘折射宽度(px)：字形边缘一圈折射带 + 内部柔和过渡为普通模糊；0=关闭(旧的高度场模型)
    int glass_rim = 0;                         // 边缘光环宽度（0.1px）
    int glass_tint = 1;                        // 固定：奶白底色 %
    int glass_tint_dark = 14;                  // 固定：暗壁纸额外加白 %
    int glass_lift = 145;                      // 提亮倍率 %
    int glass_bias = 21;                       // 提亮偏置 %
    int glass_dark = 25;                       // 深色玻璃压暗程度 %（100=完全压暗，越小越透）
    int glass_rim_light = 150;                 // 边缘光总强度 %
    int glass_rim_base = 32;                   // 固定：受光侧边缘光基础 %
    int glass_rim_spec = 0;                    // 固定：受光侧边缘光镜面 %
    int glass_rim_dark = 0;                    // 固定：背光侧边缘阴影 %
    int glass_glare = 0;                       // 固定：斜向高光带 %
    int glass_top = 7;                         // 固定：顶部受光渐变 %
    int glass_refresh_ms = 0;                  // 动态壁纸下液态玻璃重烘最短间隔(ms)；越小越流畅，0=每帧都重烘（最高帧率）

    // 输入框液态玻璃材质（独立于时钟玻璃）。未列出的项目为固定内部常量，不读写在配置中。
    int fg_blur = 3;                           // 背景模糊 sigma(px)
    int fg_refract = 150, fg_bend = 14, fg_dispersion = 3;
    int fg_height = 5;                         // 固定：高度场模糊 sigma(px)
    int fg_rim = 0;
    int fg_tint = 0, fg_tint_dark = 5, fg_lift = 120, fg_bias = 0, fg_dark = 15;
    int fg_rim_light = 140, fg_rim_base = 65, fg_rim_spec = 80, fg_rim_dark = 24, fg_glare = 0, fg_top = 7;

    int fg_edge = 60;         // 输入框边缘折射宽度(px)：与时钟 glass_edge 同一套模型（外圈折射环 + 内圈高斯模糊柔和过渡）；0=旧的高度场(bevel = fg_height*2.5)
    // 设置窗口搜索框的浅色液态玻璃（独立材质 sg_*，只影响搜索框，不参与锁屏快速调参）。
    // 可调：blur/refract/bend/dispersion/edge/lift/bias/rim_light；height/tint/tint_dark/glare/top 为固定内部常量。
    int sg_blur = 1, sg_refract = 150, sg_bend = 80, sg_dispersion = 0, sg_height = 0, sg_edge = 9;
    int sg_tint = 0, sg_tint_dark = 0, sg_lift = 139, sg_bias = 0;
    int sg_rim_light = 48, sg_glare = 0, sg_top = 0;
    // 深色输入框玻璃（自动优先暗色 / theme_field=1）：通透烟熏玻璃 + 背景色柔光边（独立于浅色玻璃）
    int fgd_dim = 12;          // 压暗程度 %：实际亮度乘子 = 1 - fgd_dim/100（0=不压暗最通透，100=全黑）
    int fgd_rim = 45;          // 边缘亮色强度 %
    int fgd_rim_soft = 60;     // 边缘亮色宽度 %（100 = 1.6px 的细线，越大越柔）
    int fgd_rim_sat = 390;     // 边缘亮色的饱和度 %（100 = 原背景色，越大越明显带背景色相）
    // 日期文字是独立的磨砂文字，不参与液态玻璃折射；仍放在开发者设置的 LiquidGlass 调试里。
    int date_blur = 20;        // 日期文字背景的高斯模糊 sigma（0=不模糊）
    int date_white_mask = 25;  // 在原有日期颜色上额外叠加的纯白遮罩强度 %（0=保持原样，100=纯白）

    std::wstring clock_font;                   // 空=自动
    std::wstring text_font;                    // 空=自动

    // ---- [advanced] ----
    bool log = false;
    bool tune_enabled = false;                 // 临时参数调试：1=锁屏右上角显示调参图标（默认关闭）
    bool sg_geo = false;                       // 设置窗口搜索框调试：1=侧边栏悬浮卡垫大张几何底图（高级页独立开关）

    static Config Load(const std::wstring& path);
    bool Save(const std::wstring& path) const;
};

bool IsZh(const Config& c);
std::wstring Tr(const Config& c, const wchar_t* zh, const wchar_t* en);
std::wstring GetExeDir();
std::wstring GetExePath();
std::wstring GetConfigPath();
std::wstring GetDataDir();
