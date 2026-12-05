// SPDX-FileCopyrightText: 2026 BH2VOQ <https://github.com/BH2VOQ>
// SPDX-License-Identifier: GPL-3.0-or-later
//
// 本文件是 RLPlayer 的一部分，以 GNU 通用公共许可证第 3 版（或更新版本）发布。
// 完整条款见仓库根目录的 LICENSE 文件。
//
// ui_page.h — RLPlayer 界面骨架（单页应用外壳）
//
// 设计取向：Roon 式「左导航 + 主内容 + 右队列 + 底部播放条」。
// 设计思路：以【专辑】为一等公民，而不是让用户翻目录树；搜索是全局的。
//
// 主题：全部颜色走 CSS 变量，html[data-theme] 切换三套主题（深色 / 白色 / 浅蓝）。
// 规律：组件样式里【不允许再出现硬编码颜色】，否则换主题时必然漏掉某块 ——
// 这是本轮加主题时定的规矩。
#pragma once
#include <string>
#include <fstream>
#include <cstdlib>
#include <algorithm>
#include <cctype>
#include "../version.h"
#include "i18n.h"
#include "platform/path.h"

namespace rta::net {

// 1.1.4-beta10 页面内自检的触发标志：<state>/selftest-request 存在 ⟹ 页面加载时自动跑用例。
// 由 tools/rtaweb.cpp 的 /api/selftest/request 创建、/api/selftest/report 删除（一次性）。
inline bool selftest_flag_present() {
    std::string dir;
    if (const char* env = std::getenv("RLPLAYER_STATE_DIR")) { if (*env) dir = env; }
    if (dir.empty()) {
        const std::string cfg = platform::config_dir_utf8();
        dir = cfg.empty() ? platform::module_dir_utf8() : cfg;
    }
    while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
    if (dir.empty()) return false;
    std::ifstream f(dir + "/selftest-request");
    return f.good();
}

// 读 state 目录下 rlplayer-settings.conf 的单个键（小写、去空白）。缺失返回空串。
// 这是**界面偏好的唯一持久化位置**：配置在 Application Support 里，跟着用户走，不跟版本走。
inline std::string read_conf_value(const char* key) {
    if (!key || !*key) return "";
    std::string conf_path;
    if (const char* env = std::getenv("RLPLAYER_STATE_DIR")) {
        if (*env) conf_path = std::string(env) + "/rlplayer-settings.conf";
    }
    if (conf_path.empty()) {
        std::string cfg = rta::platform::config_dir_utf8();
        if (!cfg.empty()) conf_path = cfg + "/rlplayer-settings.conf";
        else conf_path = "rlplayer-settings.conf";
    }
    std::ifstream f(conf_path);
    if (!f) return "";
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
        if (k != key) continue;
        std::string v = line.substr(eq + 1);
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
        while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
        for (char& c : v) c = (char)std::tolower((unsigned char)c);
        return v;
    }
    return "";
}

// 兼容旧调用点（只关心 lang）
inline std::string read_conf_lang_from_state() { return read_conf_value("lang"); }

inline std::string rta_ui_page(const std::string& lang = "zh") {
    std::string l = lang;
    for (char& c : l) c = (char)std::tolower((unsigned char)c);
    std::string eff = "zh";
    bool from_conf = false;
    if (l == "en") {
        eff = "en";
        from_conf = true;
    } else {
        std::string conf_l = read_conf_value("lang");
        if (conf_l == "en" || conf_l == "zh") { eff = conf_l; from_conf = true; }
    }
    // 主题与界面风格同样以配置为准：这样换版本、清 WebKit 缓存都不会把用户的外观打回默认。
    std::string conf_theme = read_conf_value("theme");
    const bool theme_from_conf = (conf_theme == "dark" || conf_theme == "light" || conf_theme == "blue");
    const std::string theme = theme_from_conf ? conf_theme : "dark";
    std::string conf_style = read_conf_value("uistyle");
    const bool style_from_conf = (conf_style == "apple" || conf_style == "classic");
    const std::string style = style_from_conf ? conf_style : "apple";

    const char* src = from_conf ? "conf" : "default";
    std::string h;
    h += std::string("<!doctype html><html lang=") + eff + " data-lang=" + eff +
         " data-lang-src=" + src +
         " data-theme=" + theme + " data-theme-src=" + (theme_from_conf ? "conf" : "default") +
         " data-uistyle=" + style + " data-uistyle-src=" + (style_from_conf ? "conf" : "default") +
         "><head><meta charset=utf-8>";
    h += "<meta name=viewport content='width=device-width,initial-scale=1'>";
    h += "<title>RLPlayer</title>";
    // theme-color 决定 Edge「应用窗口」标题栏/边框的颜色；不设就是系统白，跟深色本体割裂。
    h += "<meta name=theme-color content='#161618'>";
    h += "<link rel=icon type='image/png' href='/favicon.png'>";
    h += rta_i18n_head_script();
    // Apply remembered theme before CSS/first paint, not only at body-end app.js.
    // localStorage 只是"配置里还没有值"时的兜底，绝不允许它盖掉磁盘上的持久设置。
    h += "<script>(function(){try{var d=document.documentElement;"
         "if(!d||!d.dataset)return;"
         "if(d.dataset.themeSrc!=='conf'){var t=localStorage.getItem('rta-theme');"
         "if(t==='light'||t==='blue'||t==='dark')d.dataset.theme=t;}"
         "if(d.dataset.uistyleSrc!=='conf'){var u=localStorage.getItem('rta-uistyle');"
         "d.dataset.uistyle=u==='classic'?'classic':'apple';}"
         "}catch(e){}})();</script>";
    h += "<style>";
    // ---------- 主题变量 ----------
    // 2026-10-25（Apple Music 风格重构）：三套配色整体换成 Apple Music 体系 ——
    //   Dark  = Apple Music 深色（近黑底 #161618 + 珊瑚红 #fa2d48 强调）
    //   Light = Apple Music 浅色（纯白底 + 极轻灰分层，对标用户截图）
    //   Blue  = Hi-Fi 冰蓝（保留原有冰蓝取向，但补齐毛玻璃边框/阴影变量）
    // 组件里【仍然不许出现硬编码颜色】—— 全部走这里的变量。
    // 2026-10-27（L-4）：--card 是卡片底色，三套主题都必须定义。
    // 历史上 5 处 var(--card)（ui_page.h:1042/:1045 + ui_script.h:2300/:2302/:7654 的内联样式）
    // 全部因它未定义而失效：var() 替换失败 ⟹ 整条 background 声明在「计算值阶段」作废，
    // 不会回退到更早的竞争声明 ⟹ .model-card / .preset-card（仅非 active 态）背景退化成
    // rgba(0,0,0,0)（透明）。修法（用户指定：优先补定义，不换引用）：各主题按自己的 --bg3 补齐。
    h += ":root{color-scheme:dark;"
         "--bg:#161618;--bg2:#1e1e22;--bg3:#26262b;--card:#26262b;"
         "--peq-hd:#26262b;--peq-r1:#1c1c20;--peq-r2:#1e1e22;"
         "--topbg:rgba(22,22,24,.82);"
         "--barbg:rgba(40,40,46,.78);--bar-border:rgba(255,255,255,.12);--bar-shadow:0 16px 44px rgba(0,0,0,.55),0 2px 10px rgba(0,0,0,.30);"
         "--line:rgba(255,255,255,.08);--line2:rgba(255,255,255,.13);"
         "--hov:rgba(255,255,255,.06);--hov2:rgba(255,255,255,.11);"
         "--field:rgba(255,255,255,.07);--crumb:rgba(22,22,24,.92);"
         "--txt:#f5f5f7;--txt2:#d2d2d7;--mut:#86868b;--mut2:#6e6e73;"
         "--acc:#fa2d48;--acc2:#ff375f;--acc-weak:rgba(250,45,72,.16);--acc-text:#ff697d;"
         "--nav-on:rgba(255,255,255,.10);--nav-on-text:#ffffff;"
         "--cvbg:#242429;--phbg:linear-gradient(135deg,#2a2a30,#1c1c20);--ph-txt:rgba(255,255,255,.16);"
         "--shadow:rgba(0,0,0,.42);--track:rgba(255,255,255,.12);--toast:rgba(32,32,36,.96);"
         "--ok:#30d158;--ok-bg:rgba(48,209,88,.14);--ok-line:rgba(48,209,88,.32);--ok-text:#66e384;"
         "--warn:#ffd60a;--danger:#ff453a;--bp-direct:#bf5af2;"
         // 圆角 / 阴影 / 侧栏宽度：只定义在 :root。light/blue 覆盖的是**颜色**变量，
         // 下面这些引用 --line/--shadow/--acc-weak，它们本身就是主题变量 ⟹ 三套主题自动跟随。
         "--r-lg:14px;--r-md:10px;--r-sm:8px;"
         "--sh1:0 1px 2px var(--shadow);--sh2:0 12px 32px -18px var(--shadow);"
         "--sidew:226px;"
         "}";
    // Apple Music 浅色主题（对标用户截图：白底 + 灰分层 + 珊瑚红强调）
    h += "html[data-theme=light]{color-scheme:light;"
         "--bg:#ffffff;--bg2:#f2f2f6;--bg3:#f7f7fa;--card:#f7f7fa;"
         "--peq-hd:#eef0f5;--peq-r1:#ffffff;--peq-r2:#f6f7fa;"
         "--topbg:rgba(255,255,255,.85);"
         "--barbg:rgba(246,246,249,.84);--bar-border:rgba(0,0,0,.085);--bar-shadow:0 12px 38px rgba(0,0,0,.13),0 2px 8px rgba(0,0,0,.05);"
         "--line:rgba(0,0,0,.08);--line2:rgba(0,0,0,.13);"
         "--hov:rgba(0,0,0,.045);--hov2:rgba(0,0,0,.08);"
         "--field:rgba(0,0,0,.05);--crumb:rgba(255,255,255,.92);"
         "--txt:#1d1d1f;--txt2:#3a3a3c;--mut:#6e6e73;--mut2:#86868b;"
         "--acc:#fa2d48;--acc2:#ff375f;--acc-weak:rgba(250,45,72,.11);--acc-text:#d71935;"
         "--nav-on:rgba(0,0,0,.068);--nav-on-text:#1d1d1f;"
         "--cvbg:#ededf2;--phbg:linear-gradient(135deg,#f2f2f7,#e5e5ea);--ph-txt:rgba(0,0,0,.18);"
         "--shadow:rgba(0,0,0,.10);--track:rgba(0,0,0,.10);--toast:rgba(255,255,255,.96);"
         "--ok:#248a3d;--ok-bg:rgba(36,138,61,.10);--ok-line:rgba(36,138,61,.25);--ok-text:#1e7033;"
         "--warn:#b25000;--danger:#d70015;--bp-direct:#8944ab;"
         "}";
    // Hi-Fi 冰蓝主题
    h += "html[data-theme=blue]{color-scheme:light;"
         "--bg:#f8faff;--bg2:#ecf2fc;--bg3:#f1f6fe;--card:#f1f6fe;"
         "--peq-hd:#e5effd;--peq-r1:#f8faff;--peq-r2:#edf4fd;"
         "--topbg:rgba(248,250,255,.85);"
         "--barbg:rgba(242,247,255,.85);--bar-border:rgba(15,60,130,.10);--bar-shadow:0 12px 36px rgba(15,50,110,.13),0 2px 8px rgba(15,50,110,.05);"
         "--line:rgba(15,55,115,.09);--line2:rgba(15,55,115,.15);"
         "--hov:rgba(15,55,115,.05);--hov2:rgba(15,55,115,.09);"
         "--field:rgba(15,55,115,.055);--crumb:rgba(248,250,255,.92);"
         "--txt:#0d203b;--txt2:#253d5b;--mut:#556f92;--mut2:#7a92b2;"
         "--acc:#0066cc;--acc2:#2b84ea;--acc-weak:rgba(0,102,204,.12);--acc-text:#0052a3;"
         "--nav-on:rgba(0,75,165,.085);--nav-on-text:#0d203b;"
         "--cvbg:#e1ecfc;--phbg:linear-gradient(135deg,#e6f0ff,#d5e5ff);--ph-txt:rgba(13,32,59,.18);"
         "--shadow:rgba(13,32,59,.12);--track:rgba(13,32,59,.10);--toast:rgba(255,255,255,.97);"
         "--ok:#0f766e;--ok-bg:rgba(15,118,110,.10);--ok-line:rgba(15,118,110,.25);--ok-text:#0b5f59;"
         "--warn:#b45309;--danger:#c2410c;--bp-direct:#4338ca;"
         "}";
    h += "*{box-sizing:border-box;margin:0;padding:0}html,body{height:100%}";
    h += "body{font:13px/1.5 Inter,'Segoe UI Variable','Segoe UI',system-ui,sans-serif;background:var(--bg);color:var(--txt);overflow:hidden;-webkit-font-smoothing:antialiased}";
    h += "button{font:inherit;color:inherit;background:none;border:0;cursor:pointer}input,select{font:inherit;color:inherit}";
    h += "a{color:inherit;text-decoration:none}";
    // 2026-10-23 用户 261023-04 #8：深色主题下曲目页「默认排序」下拉的**菜单列表**看不清。
    // 原因：<select> 本体有 color:var(--txt)（浅色字），但 <option> 没有显式 background —— 弹层
    // 在某些宿主（WebView2 / 高对比主题）按系统浅底渲染，于是浅字压浅底。
    // 修法：全局给 select / option 都定死 color+background（三套主题都走 CSS 变量），
    //       不依赖浏览器对 <option> 的默认配色。:checked 项再给强调色，键盘/鼠标都看得清。
    h += "select{color:var(--txt);background-color:var(--field)}";
    h += "select option{background-color:var(--bg2);color:var(--txt)}";
    // 选中项不写死「白字 + 强调蓝」（#3b82f6 底上白字对比度只有 3.68:1）；交给系统高亮，
    // 其余选项统一 bg2/txt，深色 16:1 / 浅色 14:1，菜单怎么弹都读得清。
    h += "select option:checked{background-color:var(--acc-weak);color:var(--acc-text)}";
    h += "select option:disabled{color:var(--mut2)}";
    // 2026-10-25（mac 控件协调）：macOS 原生壳是 NSWindow + FullSizeContentView，
    // 左栏通顶（grid-row: 1/3），顶部预留 42px 红绿灯安全区，品牌区紧接在下方。
    // 2026-10-25（Apple Music 风格重构）：外壳网格改成「通顶侧栏 + 大字报顶栏 + 悬浮播放胶囊」。
    //   · 播放胶囊 .bar 改为 position:fixed 悬浮 ⟹ #app 只需 2 行：60px 顶栏 + 1fr 主内容区。
    //   · 侧栏 .side 用 grid-row:1/3 跨全高（从 y=0 到 y=100vh，绝不被底栏切断）。
    h += "#app{display:grid;grid-template-columns:var(--sidew) 1fr;grid-template-rows:60px 1fr;height:100vh;background:var(--bg);position:relative}";
    // 2026-10-26（C-1 修复，debug/20261026-01）：右侧队列/歌词抽屉改为「全尺寸悬浮圆角卡片」。
    // 旧版：>1240px 时 #right 占网格第三列 340px（直角、非悬浮，最大化时退化为贴边直角窗）；
    //       ≤1240px 才走 position:fixed 悬浮毛玻璃卡片 —— 悬浮/占位的适用范围做反了。
    // 新版：网格不再保留第三列（#app 两列布局，主区吃满剩余宽度）；#right 在**所有**尺寸下
    //       都是 position:fixed 悬浮圆角毛玻璃卡片（Apple Music 风格，用户 2026-10-26 拍板方案 1）。
    // #right 永不占位 ⟹ 网格定义里不再有 340px 第三列，旧 #app.noq 的三列切换也随之失效，
    // 改由 #right 自身的 display 控制显隐。
    h += "#app.noq #right{display:none}";
    // 2026-10-23（UI 评审 #1/#3/#9/#18）：窄窗口（≤1240px）右侧队列/歌词抽屉会吃掉 340px，
    // 把主区挤到窄窗 → 曲目名被压成 0 宽、专辑网格只剩 2 列。窄窗默认收起抽屉，主区优先。
    // 2026-10-25（修复左侧栏伸缩跳动）：@media(max-width:1240px) 原来把第一列写成 200px，
    // 而 #app.noq 写的是 var(--sidew)(226px) 且选择器权重更高（1 ID + 1 class > 1 ID）⟹
    // 开关右侧队列抽屉（切换 .noq）时，左侧边栏会在 226px 与 200px 之间来回跳动 26px！
    // 修法：第一列在所有断点下恒用 var(--sidew)，右侧抽屉以 Apple Music 悬浮毛玻璃卡片弹出。
    // 2026-10-26（C-1）：悬浮卡片样式从媒体查询提升为全尺寸默认 —— 任何窗口宽度（含最大化）
    // 下 #right 都是同一张悬浮圆角卡片，只有窄窗（≤1240px）默认收起以保护主区可读性。
    h += "#app.qopen:not(.noq):not(.setmode) #right{display:flex;position:fixed;top:68px;right:18px;bottom:92px;width:320px;z-index:20;border-radius:14px;border:1px solid var(--bar-border,var(--line2));background:var(--barbg);backdrop-filter:blur(32px) saturate(190%);-webkit-backdrop-filter:blur(32px) saturate(190%);box-shadow:var(--bar-shadow)}";
    // 窄窗口下曲目行按「歌名 > 艺术家 > 规格」优先级收列，绝不把歌名压成 0 宽（评审 #3/#18 的根因兜底）
    h += ".trow-track .ar,.trow-track .bd{overflow:hidden}";
    // 2026-10-26（B-3 配套）：这两条 `!important` 会**整条覆盖**行内 grid ⟹ 必须同步加上第 7 列 26px，
    // 否则窄窗下「+」被挤成 0 宽，B-3 的入口在 1400px 以下就消失了（等于修了又坏）。
    // 收列顺序保持原口径：先收「规格」列（0px），「+」列始终保留。
    h += "@media (max-width:1400px){.trow-track{grid-template-columns:28px 24px minmax(120px,1.8fr) minmax(0,1fr) 0px 58px 26px!important}}";
    h += "@media (max-width:1120px){.trow-track{grid-template-columns:28px 24px minmax(0,1fr) minmax(0,.9fr) 0px 58px 26px!important}}";
    
    // 顶栏（第 2 列起，右侧通底，左侧与主内容对齐）
    // 2026-10-25（Apple Music 风格重构）：顶栏变成半透明毛玻璃大字报
    h += ".top{grid-column:2/-1;grid-row:1;display:flex;align-items:center;gap:12px;height:60px;padding:0 24px 0 28px;background:var(--topbg);backdrop-filter:blur(20px);-webkit-backdrop-filter:blur(20px);border-bottom:1px solid var(--line);position:relative;z-index:9;min-width:0;box-sizing:border-box}";
    // 1.1.4-beta6（审计 L3）：标题原来 flex:0 1 auto 会被同行的长计数/搜索框挤到比文字还窄
    //（1024x640 下「设置」渲染成「设..」）。改为不许收缩：要省略只按 max-width 省略，
    // 让可收缩的 .pcnt / .search 先让位。
    h += ".ptitle{font-weight:750;font-size:24px;letter-spacing:-0.5px;color:var(--txt);white-space:nowrap;overflow:hidden;text-overflow:ellipsis;max-width:260px;flex:0 0 auto;line-height:1.2}";
    // 1.1.4-beta6（审计 L3）：计数文案（「所有参数都在这里…」这类）允许收缩并省略，
    // 不能再把页标题挤没；只有在窄窗才限制最大宽度。
    h += ".pcnt{font-size:12px;font-weight:500;color:var(--mut);white-space:nowrap;flex:0 1 auto;min-width:0;overflow:hidden;text-overflow:ellipsis;margin-top:4px;max-width:340px}";
    h += ".ptools{display:flex;align-items:center;gap:4px;flex:none}";
    h += ".wctl{display:none;align-items:center;margin-left:2px;margin-right:-10px;flex:none}";
    h += "html.webview2 .wctl{display:flex}";
    // 2026-10-25（mac 控件协调）：machost 下隐藏 Windows 的 min/max/close
    h += "html.machost .wctl{display:none!important}";
    h += ".wbtn{width:44px;height:52px;border-radius:0;display:grid;place-items:center;color:var(--mut);transition:.12s}";
    h += ".wbtn:hover{background:var(--hov);color:var(--txt)}";
    h += ".wbtn.close:hover{background:#e81123;color:#fff}";
    h += ".wbtn svg{width:12px;height:12px}";
    // ---------- 261024-04 #1：窗口边缘拉伸热区（页面发起 resize） ----------
    h += "html.webview2 #rzHot{position:fixed;inset:0;z-index:2147483000;pointer-events:none}";
    h += "html.webview2 #rzHot i{position:fixed;display:block;pointer-events:auto;background:transparent}";
    h += "html.webview2 #rzHot .rz-l{left:0;top:0;bottom:0;width:5px;cursor:ew-resize}";
    h += "html.webview2 #rzHot .rz-r{right:0;top:0;bottom:0;width:var(--rzband,5px);cursor:ew-resize}";
    h += "html.webview2 #rzHot .rz-t{left:0;right:0;top:0;height:5px;cursor:ns-resize}";
    h += "html.webview2 #rzHot .rz-b{left:0;right:0;bottom:0;height:5px;cursor:ns-resize}";
    h += "html.webview2 #rzHot .rz-tl{left:0;top:0;width:10px;height:10px;cursor:nwse-resize}";
    h += "html.webview2 #rzHot .rz-tr{right:0;top:0;width:10px;height:10px;cursor:nesw-resize}";
    h += "html.webview2 #rzHot .rz-bl{left:0;bottom:0;width:10px;height:10px;cursor:nesw-resize}";
    h += "html.webview2 #rzHot .rz-br{right:0;bottom:0;width:10px;height:10px;cursor:nwse-resize}";
    h += "html.webview2 .rz-edge-inset{border-right:var(--rzband,5px) solid transparent!important}";
    // 搜索框：flex:0 1 320px
    h += ".search{flex:0 1 320px;min-width:140px;margin-left:12px;position:relative;display:flex;align-items:center}";
    h += ".search input{width:100%;height:32px;padding:0 32px 0 32px;border-radius:8px;border:1px solid var(--line);background:var(--field);transition:.15s;font-size:12.5px;box-sizing:border-box;color:var(--txt)}";
    h += ".search input:focus{outline:0;border-color:var(--acc);box-shadow:0 0 0 3px var(--acc-weak)}";
    h += ".search svg{position:absolute;left:10px;top:50%;margin-top:-7px;opacity:.4;pointer-events:none}";
    h += ".search .q-clear{position:absolute;right:8px;top:50%;transform:translateY(-50%);background:none;border:none;color:var(--mut2);font-size:16px;line-height:1;cursor:pointer;padding:2px 6px;border-radius:50%;display:inline-flex;align-items:center;justify-content:center;transition:.15s}";
    h += ".search .q-clear:hover{color:var(--txt);background:var(--hov)}";
    h += ".nav-badge{position:absolute;top:2px;right:2px;background:var(--acc);color:#fff;border-radius:10px;font-size:9.5px;padding:0 5px;line-height:14px;font-weight:600;pointer-events:none}";
    h += ".t2.t-next{color:var(--mut2);font-size:11px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;margin-top:2px}";
    h += "@keyframes spin{from{transform:rotate(0deg)}to{transform:rotate(360deg)}}";
    h += ".spinning svg{animation:spin 1s linear infinite}";
    h += ".btn:focus-visible,.ibtn:focus-visible,.k:focus-visible{outline:2px solid var(--acc);outline-offset:2px}";
    h += "button:disabled,.btn:disabled{opacity:.45;cursor:not-allowed}";
    h += ".sp{flex:1}.ibtn{width:32px;height:32px;border-radius:var(--r-sm);display:grid;place-items:center;color:var(--mut);transition:.15s;flex:none}";
    h += ".ibtn:hover{background:var(--hov2);color:var(--txt)}.ibtn.on{background:var(--acc-weak);color:var(--acc)}";
    // 主题切换
    h += ".themes{display:flex;gap:6px;align-items:center;margin-right:4px;flex:none}";
    h += ".sw{width:18px;height:18px;border-radius:50%;border:1px solid var(--line);cursor:pointer;transition:.15s;position:relative}";
    h += ".sw:hover{transform:scale(1.12)}";
    h += ".sw.on{box-shadow:0 0 0 2px var(--acc)}";
    h += ".sw[data-theme=light]{background:linear-gradient(135deg,#ffffff,#e2e2e7);border-color:rgba(0,0,0,.15)}";
    h += ".sw[data-theme=dark]{background:linear-gradient(135deg,#2c2c2e,#161618);border-color:rgba(255,255,255,.2)}";
    h += ".sw[data-theme=blue]{background:linear-gradient(135deg,#cce0ff,#0066cc);border-color:rgba(0,102,204,.3)}";
    // 侧栏（左侧全高 0..100vh，宽度锁死 var(--sidew)，绝不随右侧抽屉或内容伸缩）
    h += ".side{grid-column:1;grid-row:1/3;width:var(--sidew);min-width:var(--sidew);max-width:var(--sidew);background:var(--bg2);border-right:1px solid var(--line);padding:12px 12px 14px;overflow-y:auto;display:flex;flex-direction:column;gap:2px;-webkit-user-select:none;user-select:none;box-sizing:border-box}";
    h += ".side .sp{flex:1;min-height:12px}";
    // 导航图标着 Apple Music 强调色（--acc）
    h += ".side .nav svg{width:17px;height:17px;flex:none;color:var(--acc)}";
    h += ".side-top{display:none}";
    h += "html.machost .side-top{display:block;height:38px;flex:none;margin:-12px -12px 4px;padding:0 14px}";
    // 侧栏底部左下角品牌徽标
    h += ".side-brand{display:flex;align-items:center;gap:10px;padding:10px 10px 2px;margin-top:6px;border-top:1px solid var(--line);flex:none;box-sizing:border-box;-webkit-user-select:none;user-select:none}";
    // 1.1.3.2：侧栏品牌位改放真实 logo 图片（黑底白声波，见 res/rlplayer-64.png / app_icon.h），
    // 不再用红色 "R" 圆形占位。圆角随图标本身的圆角方形，禁掉原生图片拖拽以免抢窗口拖动。
    h += ".logo{width:28px;height:28px;border-radius:7px;object-fit:contain;display:block;flex:none;-webkit-user-drag:none;user-select:none}";
    h += ".ttl{font-size:12.5px;font-weight:600;color:var(--txt);line-height:1.25}";
    h += ".ttl .ver-badge{display:inline-block;margin-left:6px;padding:1px 6px;border-radius:6px;font-size:10px;font-weight:600;color:var(--mut);background:var(--hov);border:1px solid var(--line);vertical-align:1px;font-variant-numeric:tabular-nums}";
    h += ".ttl small{display:block;font-size:9px;font-weight:500;color:var(--mut);letter-spacing:.6px;margin-top:1px}";
    h += ".nav{display:flex;align-items:center;gap:10px;padding:8px 11px;border-radius:8px;color:var(--txt);cursor:pointer;font-weight:450;transition:background .12s;white-space:nowrap;overflow:hidden;font-size:13px}";
    h += ".nav:hover{background:var(--hov)}";
    h += ".nav.on{background:var(--nav-on);color:var(--nav-on-text);font-weight:600}";
    h += ".sec{margin:14px 11px 5px;font-size:11px;letter-spacing:0.5px;color:var(--mut);font-weight:600;text-transform:none}";
    h += ".side-brand + .sec{margin-top:6px}";
    // 主区
    h += "#app.setmode .crumb{display:none}";
    h += ".main{grid-column:2;grid-row:2;overflow:auto;position:relative;display:flex;flex-direction:column;padding-bottom:92px;box-sizing:border-box}";
    h += ".main>.pad{padding:18px}";
    h += ".btn{padding:6px 13px;border-radius:8px;background:var(--hov);border:1px solid var(--line);font-size:12px;transition:.14s;white-space:nowrap}";
    h += ".btn:hover{background:var(--hov2)}";
    // 禁用态只动透明度与指针 —— 三个主题下都不需要额外配色（标签写回批任务进行中用）
    h += ".btn:disabled{opacity:.45;pointer-events:none}";
    h += ".btn.pri{background:linear-gradient(180deg,var(--acc),var(--acc2));border-color:transparent;color:#fff;font-weight:600;box-shadow:0 2px 12px var(--acc-weak)}";
    h += ".btn.pri:hover{filter:brightness(1.08)}";
    // 专辑网格
    h += ".grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(152px,1fr));gap:16px;padding:18px}";
    h += ".card{cursor:pointer;transition:.16s;border-radius:11px;padding:7px;margin:-7px}";
    // 1.1.4-beta8（性能）：大库（实测 1502 张专辑）离屏卡片跳过布局/绘制/样式计算。
    // 滚动和翻页时只处理视口附近的卡片；contain-intrinsic-size 用实测卡片尺寸占位，
    // 避免滚动条长度跳动。长列表（曲目/最近播放等）同理。
    h += ".grid>.card{content-visibility:auto;contain-intrinsic-size:196px 250px}";
    h += "#list>.trow,#list>.row{content-visibility:auto;contain-intrinsic-size:auto 45px}";
    h += ".card:hover{background:var(--hov)}";
    h += ".card .cv{aspect-ratio:1;border-radius:9px;background:var(--cvbg) center/cover no-repeat;border:1px solid var(--line);position:relative;overflow:hidden;box-shadow:0 4px 16px var(--shadow)}";
    h += ".card .cv .ph{position:absolute;inset:0;display:grid;place-items:center;font-size:30px;font-weight:800;color:var(--ph-txt);background:var(--phbg)}";
    h += ".card .cv img{position:absolute;inset:0;width:100%;height:100%;object-fit:cover;display:block}";
    h += ".card .cv .pl{position:absolute;right:7px;bottom:7px;width:32px;height:32px;border-radius:50%;background:var(--acc);display:grid;place-items:center;opacity:0;transform:translateY(5px);transition:.16s;box-shadow:0 3px 12px var(--shadow)}";
    h += ".card:hover .cv .pl{opacity:1;transform:none}";
    h += ".card .nm{font-size:12.5px;font-weight:600;margin-top:9px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}";
    h += ".card .ar{font-size:11px;color:var(--mut2);white-space:nowrap;overflow:hidden;text-overflow:ellipsis;margin-top:2px}";
    // 专辑头
    h += ".ahead{display:flex;gap:20px;padding:22px 22px 16px;align-items:flex-end}";
    h += ".ahead .cv{width:168px;height:168px;border-radius:12px;background:var(--cvbg) center/cover no-repeat;border:1px solid var(--line);flex:none;box-shadow:0 10px 34px var(--shadow)}";
    h += ".ahead .info{min-width:0;padding-bottom:5px}";
    // 无封面艺术家的首字母占位必须居中在圆形/方形头像内（261024-01 顺带修：以前字母跑到圆外左上角）
    h += ".ahead .cv{position:relative;overflow:hidden}";
    h += ".ahead .cv .ph{position:absolute;inset:0;display:grid;place-items:center;font-size:46px;font-weight:800;color:var(--ph-txt);background:var(--phbg)}";
    // 2026-10-26（F-7）：艺术家头像的封面 <img> 覆盖层。
    // 以前 artistHeroHtml 用 background-image 且**不渲染 .ph** ⟹ 命中 1x1 占位图时是纯色空圆。
    // 现在 .ph 恒在底层，<img> 铺在上面、onerror 自隐（内联 display:none）⟹ 露回首字母。
    h += ".ahead .cv img{position:absolute;inset:0;width:100%;height:100%;object-fit:cover;display:block;border-radius:50%}";
    h += ".ahead .kind{font-size:10px;letter-spacing:1.4px;color:var(--mut2);font-weight:600}";
    h += ".ahead h1{font-size:26px;line-height:1.2;font-weight:750;letter-spacing:-.4px;margin:5px 0 7px;word-break:break-word;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;max-width:100%}";
        h += ".ahead .sub{font-size:12.5px;color:var(--mut);margin-bottom:13px}";
    h += ".bio-box{font-size:13px;line-height:1.75;color:var(--txt2);white-space:pre-wrap;word-break:break-word}";
    h += ".bio-box.collapsed{max-height:140px;overflow:hidden;-webkit-mask-image:linear-gradient(180deg,#000 65%,transparent)}";
    // 261024-04 #4b：资料块（AI 整理 / 简介 / 风格 / 来源）原来**没有任何 CSS**（.sec-card 只在标记里出现），
    // 于是专辑页的正文左边界几乎贴到卡片边（实测 0px）。这里补齐卡片外观 + 与设置页 .sgbody 同量级的内边距
    // （设置页卡片 = .sgroup 边框 + .sgbody padding 14px 16px）。左内边距取 18px，判据要求 ≥16px。
    h += ".sec-card{padding:14px 18px;border:1px solid var(--line);border-radius:12px;background:var(--bg2);min-width:0}";
    h += ".sec-card .sec-title{font-size:12px;font-weight:600;letter-spacing:1px;color:var(--mut2);margin-bottom:8px}";
    // 资料整理失败：只留一行「可点击重试」，绝不 toast（261024-04 #7）
    h += ".summ-retry{display:inline-flex;align-items:center;gap:6px;font-size:11.5px;color:var(--mut);cursor:pointer;padding:3px 0}";
    h += ".summ-retry:hover{color:var(--acc-text)}";
    // 专辑页顶部「后台整理曲目资料」的细进度条（不打扰：2px 线 + 一行小字，完成后自己消失）
    h += ".albprog{position:sticky;top:0;z-index:5;display:flex;align-items:center;gap:10px;padding:6px 22px;background:var(--bg);border-bottom:1px solid var(--line)}";
    h += ".albprog .t{font-size:11px;color:var(--mut2);white-space:nowrap}";
    h += ".albprog .bar{flex:1;height:2px;border-radius:2px;background:var(--track);overflow:hidden}";
    h += ".albprog .bar i{display:block;height:100%;width:0;background:var(--acc);transition:width .25s ease}";
    h += ".chip-copy{display:inline-flex;align-items:center;gap:4px;font-size:11.5px;padding:4px 10px;border-radius:6px;background:var(--hov);border:1px solid var(--line);color:var(--txt2);cursor:pointer;transition:.14s;white-space:nowrap}";
    h += ".chip-copy:hover{background:var(--hov2);color:var(--txt)}";
    // 曲目行
    h += ".trow{display:grid;grid-template-columns:34px 1fr 88px 58px;gap:11px;align-items:center;padding:8px 20px;cursor:pointer;border-radius:7px;margin:0 10px;font-size:12.5px}";
    h += ".trow:hover{background:var(--hov)}";
    h += ".trow.on{background:var(--acc-weak)}";
    h += ".trow .n{color:var(--mut2);text-align:right;font-variant-numeric:tabular-nums;font-size:11.5px}";
    h += ".trow .tt{min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}";
    h += ".trow .ar{color:var(--mut2);min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;font-size:11.5px}";
    h += ".trow .du{color:var(--mut2);text-align:right;font-variant-numeric:tabular-nums;font-size:11.5px}";
    h += ".trow .bd{font-size:9.5px;color:var(--acc-text);text-align:right;letter-spacing:.3px}";
    // 通用列表
    h += ".row{display:flex;align-items:center;gap:11px;padding:9px 18px;cursor:pointer;transition:background .1s;border-bottom:1px solid var(--line)}";
    h += ".row:hover{background:var(--hov)}.row .ico{width:20px;text-align:center;flex:none;opacity:.75}";
    h += ".row .nm{flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}.row .meta{font-size:11px;color:var(--mut2);flex:none}";
    h += ".rowdir .nm{color:var(--acc-text)}";
    // ---------- 空态（2026-10-25 Apple Music「专属精选推荐」风格首页 + Classic 居中卡片）----------
    // 2026-10-31（用户截图：底下播放胶囊遮住曲目列表最后几行）：
    //   .main 是 flex 列滚动容器，padding-bottom:92px 本来要给悬浮播放胶囊留位；
    //   但 #list 原为 flex:1（可收缩 + min-height:0）⟹ 内容超长时 #list 被压成视口高度，
    //   超出部分以「溢出」形式存在，.main 的 padding-bottom 不计入这段溢出的滚动区，
    //   实测滚到底最后一行仍压在胶囊下方 55px（1180×760、40 首专辑页）。
    //   修法：flex-shrink 改为 0（flex:1 0 auto）⟹ #list 按内容高度参与布局，
    //   .main 的 padding-bottom 才会真正成为可滚动到底的留白；内容不足时仍由 flex-grow 填满。
    h += "#list{flex:1 0 auto;display:flex;flex-direction:column;min-height:0}";
    h += ".emptystate{flex:1;display:flex;align-items:center;justify-content:center;box-sizing:border-box;padding:28px 24px}";
    h += ".emptystate .ecard{width:100%;max-width:440px;display:flex;flex-direction:column;align-items:center;text-align:center;padding:34px 34px 28px;border:1px solid var(--line);border-radius:16px;background:linear-gradient(180deg,var(--bg2),var(--bg3));box-shadow:0 18px 44px -18px var(--shadow)}";
    h += ".emptystate .eic{width:50px;height:50px;border-radius:12px;display:grid;place-items:center;background:var(--acc-weak);color:var(--acc-text);margin-bottom:14px;flex:none}";
    h += ".emptystate .ettl{font-size:15px;font-weight:650;color:var(--txt);letter-spacing:.2px;line-height:1.5}";
    h += ".emptystate .ehint{font-size:12px;line-height:1.75;color:var(--mut);margin-top:7px;max-width:330px}";
    h += ".emptystate .eacts{display:flex;gap:8px;flex-wrap:wrap;justify-content:center;margin-top:16px}";
    h += ".emptystate .eroot{display:flex;align-items:center;gap:6px;margin-top:14px;padding-top:12px;border-top:1px solid var(--line);width:100%;font-size:11px;color:var(--mut2);min-width:0}";
    h += ".emptystate .eroot span{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;text-align:left}";
    h += ".am-home{flex:1;display:flex;flex-direction:column;width:100%;max-width:1140px;margin:0 auto;padding:20px 28px 24px;box-sizing:border-box;gap:16px}";
    h += ".am-sec-hdr{display:flex;align-items:baseline;justify-content:space-between;gap:12px;margin-bottom:2px}";
    h += ".am-sec-hdr h2{font-size:17px;font-weight:750;letter-spacing:-0.3px;color:var(--txt);margin:0}";
    h += ".am-sec-hdr .sub{font-size:11.5px;color:var(--mut);font-weight:450}";
    h += ".am-hero-grid{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:16px;width:100%}";
    h += "@media (max-width:920px){.am-hero-grid{grid-template-columns:1fr}}";
    h += ".am-card{min-height:248px;border-radius:14px;padding:20px 22px;color:#fff;display:flex;flex-direction:column;justify-content:space-between;position:relative;overflow:hidden;box-shadow:0 10px 28px var(--shadow);cursor:pointer;transition:transform .18s ease,box-shadow .18s ease;-webkit-user-select:none;user-select:none;box-sizing:border-box;border:1px solid rgba(255,255,255,.12)}";
    h += ".am-card:hover{transform:translateY(-3px);box-shadow:0 16px 36px var(--shadow)}";
    h += ".am-card.c1{background:linear-gradient(145deg,#fa2d48 0%,#d81b60 55%,#8e1850 100%)}";
    h += ".am-card.c2{background:linear-gradient(145deg,#3b4cca 0%,#262a7a 52%,#141747 100%)}";
    h += ".am-card.c3{background:linear-gradient(145deg,#059669 0%,#0d9488 52%,#115e59 100%)}";
    h += ".am-card-badge,.am-card .am-kicker{align-self:flex-end;font-size:10.5px;font-weight:700;letter-spacing:0.7px;text-transform:uppercase;color:rgba(255,255,255,.86);display:flex;align-items:center;gap:4px}";
    h += ".am-card-mid{margin:auto 0;padding:8px 0}";
    h += ".am-card-title,.am-card h3{font-size:28px;font-weight:800;letter-spacing:-0.5px;line-height:1.18;color:#ffffff;text-shadow:0 2px 8px rgba(0,0,0,.22);margin:0}";
    h += ".am-card-bottom{display:flex;flex-direction:column;align-items:flex-start;gap:10px}";
    h += ".am-card-desc,.am-card p{font-size:11.5px;line-height:1.55;color:rgba(255,255,255,.88);text-shadow:0 1px 3px rgba(0,0,0,.25);margin:0 0 12px}";
    h += ".am-foot{display:flex;align-items:center;justify-content:space-between;gap:8px;width:100%}";
    h += ".am-badge{font-size:10px;font-weight:600;padding:3px 9px;border-radius:12px;background:rgba(0,0,0,.22);color:rgba(255,255,255,.88);white-space:nowrap}";
    h += ".am-pill-btn{display:inline-flex;align-items:center;justify-content:center;padding:7px 16px;border-radius:20px;background:rgba(255,255,255,.94);color:#111114;font-size:12px;font-weight:650;cursor:pointer;transition:background .14s,transform .12s;box-shadow:0 4px 12px rgba(0,0,0,.18)}";
    h += ".am-pill-btn:hover{background:#ffffff;transform:scale(1.02)}";
    h += ".am-pill-btn:active{transform:scale(0.98)}";
    h += ".am-quick-row{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:12px;width:100%}";
    // 2026-10-26（用户要求）：默认小窗（约 1180x760）下，快速开始页的
    // 「三张精选卡 + 官方推荐预设 + 常用入口」必须**同一屏放下**，不被底部播放条遮挡。
    // 可用高度 = 窗口高 - 顶栏 60 - 播放条 80(66+14) - 内容 padding 44 ≈ 576px（760 窗口）。
    // 原来的固定尺寸（卡片 min-height:248 + 预设卡 ~150 + 快捷行 ~90 + 标题/gap）合计超 620px
    // ⟹ 必然溢出、被播放条盖住。这里按**视口高度**分档压缩，大窗口保持原观感。
    //   ≤820px：卡片 200，间距收紧
    //   ≤740px：卡片 176，预设卡内边距与描述行数进一步收
    //   ≤680px：卡片 156，隐藏卡片描述（保留标题+按钮，信息不丢）
    h += "@media (max-height:820px){"
         ".am-home{padding:14px 24px 16px;gap:12px}"
         ".am-card{min-height:200px;padding:16px 18px}"
         ".am-card-title,.am-card h3{font-size:23px}"
         ".am-card-desc,.am-card p{margin-bottom:8px}"
         ".preset-card{margin-bottom:12px}"
         ".preset-grid{padding:10px 14px;gap:10px}"
         "}";
    h += "@media (max-height:740px){"
         ".am-home{padding:12px 22px 14px;gap:10px}"
         ".am-card{min-height:176px;padding:14px 16px}"
         ".am-card-title,.am-card h3{font-size:21px}"
         ".am-card-badge{font-size:9.5px;padding:3px 8px}"
         ".am-pill-btn{padding:6px 13px;font-size:11.5px}"
         ".preset-card{margin-bottom:10px}"
         ".preset-grid{padding:8px 12px;gap:8px}"
         ".preset-btn{padding:9px 11px}"
         ".am-quick-item{padding:9px 11px}"
         "}";
    h += "@media (max-height:680px){"
         ".am-card{min-height:150px;padding:12px 14px}"
         ".am-card-title,.am-card h3{font-size:19px}"
         ".am-card-desc,.am-card p{display:none}"
         ".am-quick-row{display:none}"
         "}";
    h += "@media (max-width:1060px){.am-quick-row{grid-template-columns:repeat(2,minmax(0,1fr))}}";
    h += "@media (max-width:640px){.am-quick-row{grid-template-columns:1fr}}";
    h += ".am-quick-item,.am-quick{display:flex;align-items:center;gap:11px;padding:12px 14px;border-radius:12px;background:var(--bg2);border:1px solid var(--line);cursor:pointer;transition:background .13s,border-color .13s,transform .13s;box-shadow:0 2px 8px var(--shadow);box-sizing:border-box;text-align:left}";
    h += ".am-quick-item:hover,.am-quick:hover{background:var(--hov2);border-color:var(--line2);transform:translateY(-1px)}";
    h += ".am-qico,.am-quick .ic{width:34px;height:34px;border-radius:8px;background:var(--acc-weak);color:var(--acc);display:grid;place-items:center;flex:none}";
    h += ".am-qico svg,.am-quick .ic svg{width:17px;height:17px;stroke:currentColor}";
    h += ".am-qtext,.am-quick .tx{min-width:0;flex:1}";
    h += ".am-qtitle,.am-quick .nm{font-size:12.5px;font-weight:650;color:var(--txt);white-space:nowrap;overflow:hidden;text-overflow:ellipsis;display:block}";
    h += ".am-qdesc,.am-quick .ds{font-size:11px;color:var(--mut);margin-top:2px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;display:block}";
    // 英文比中文宽 1.5~2 倍：中文单行放得下的标签，英文会被裁成 "Mount Streaming Se…"。
    // 规则只对 data-lang=en 生效，中文版排版一点不动。
    //   · 快捷入口标题/说明允许折到两行（行高收紧，卡片高度只多一点）；
    //   · 预设卡片顶栏允许换行，徽标不再挤进标题（"★ DSD unsupported" 之前压住了 "DSD Upsampling"）。
    h += "html[data-lang=en] .am-qtitle,html[data-lang=en] .am-quick .nm{white-space:normal;overflow:visible;text-overflow:clip;line-height:1.3}";
    h += "html[data-lang=en] .am-qdesc,html[data-lang=en] .am-quick .ds{white-space:normal;overflow:visible;text-overflow:clip;line-height:1.35}";
    h += "html[data-lang=en] .preset-btn-top{flex-wrap:wrap;row-gap:2px}";
    h += "html[data-lang=en] .preset-btn-badge{white-space:nowrap}";
    h += ".am-rootline{display:flex;align-items:center;gap:6px;font-size:11px;color:var(--mut2);padding-top:4px}";
    h += ".empty{padding:44px 20px;text-align:center;color:var(--mut2);font-size:12.5px;line-height:2}";
    h += "#list:has(> .empty){display:flex;align-items:center;justify-content:center;box-sizing:border-box;padding:28px}";
    // 内容区在宽屏下有可读性上限，避免列表/空态被拉到屏幕最右形成空旷感；网格自身仍自适应列数。
    // 2026-10-26（C-2 修复，debug/20261026-01）：专辑网格 #list>.grid 放开限宽 —— 用户要求
    // 「根据窗口大小自动排列，不要固定窗口大小往里铺专辑封面」。外层 max-width:1180px 把内层
    // repeat(auto-fill,minmax(152px,1fr)) 的响应式列数框死了：宽屏下两侧留白、封面数不再增长。
    // 现在：#list>.grid 不限宽（.grid 自身的 auto-fill 列数随窗口宽度自动增减）；
    //       .main>.pad（曲目列表）与 #setpage>.pad（设置页表单）**保留** 1180px 限宽——
    //       行式内容拉到超宽会严重损害可读性（一行文字横跨 2000px 扫视不动）。
    h += "#list>.grid{box-sizing:border-box}";
    h += ".main>.pad,#setpage>.pad{max-width:1180px;margin-left:auto;margin-right:auto;box-sizing:border-box}";
    // ---------- 流媒体页：网格 / 列表双显示（2026-10-28 用户要求「跟专辑用一个显示方式」） ----------
    // 网格卡**直接复用专辑页那整套** .grid/.card/.cv/.ph/.nm/.ar（封面圆角、尺寸、悬停、
    // 播放角标全部同源），这里只补两件事：
    //   ① 工具条上的「网格 / 列表」分段控件 —— 底座是既有 .btn，.rvtog 只加选中态；
    //   ② 卡片同时带 .row/.rowdir。验收脚本 tools/sourcecheck.js 用 `#list .rowdir` 与
    //      `#list .row:not(.rowdir)` 找目录行/曲目行；带上这两个 class 后网格模式下两种
    //      选择器照样命中，脚本零改动。代价是 .row 的 flex 布局会套到卡片上，所以下面用
    //      `#list .rgrid>.card.row` 的高优先级把它还原成卡片布局 —— .row 本身一个字没改，
    //      专辑页与其它页面的行式列表完全不受影响。
    h += ".rvtog{display:inline-flex;align-items:center;gap:4px}";
    h += ".rvtog .btn{display:inline-flex;align-items:center;gap:5px;padding:5px 11px}";
    h += ".rvtog .btn svg{width:14px;height:14px;flex:none;opacity:.78}";
    h += ".rvtog .btn.on{background:var(--acc-weak);border-color:var(--acc);color:var(--acc-text);font-weight:600}";
    h += ".rvtog .btn.on svg{opacity:1}";
    h += "#list .rgrid>.card.row{display:block;gap:0;align-items:stretch;padding:7px;margin:-7px;border-bottom:0;transition:.16s}";
    // 空目录：保留「返回上一级」行时仍要原来的居中空态（与 #list:has(> .empty) 同一组数值）
    h += "#list>.rempty{flex:1;display:flex;align-items:center;justify-content:center;box-sizing:border-box;padding:28px}";
    // 文件夹：地址栏
    h += ".pathbar{display:flex;gap:8px;align-items:center;padding:12px 18px;border-bottom:1px solid var(--line);position:sticky;top:0;background:var(--bg);z-index:4}";
    h += ".pb{width:30px;height:30px;border-radius:8px;border:1px solid var(--line);background:var(--hov);font-size:13px;flex:none}";
    h += ".pb:hover{background:var(--hov2)}";
    h += ".pin{flex:1;min-width:0;padding:7px 11px;border-radius:8px;border:1px solid var(--line);background:var(--field);font-size:12px;font-family:ui-monospace,Consolas,monospace}";
    h += ".pin:focus{outline:0;border-color:var(--acc);box-shadow:0 0 0 3px var(--acc-weak)}";
    h += ".psel{max-width:200px;padding:7px 9px;border-radius:8px;border:1px solid var(--line);background:var(--field);font-size:12px}";
    h += ".frows{padding-bottom:20px}";
    h += ".row .nm.dir{color:var(--acc-text);font-weight:550}";
    // 播放队列主视图
    h += ".qlist2{padding:4px 0 24px}";
    h += ".qrow{display:flex;align-items:center;gap:12px;padding:9px 18px;cursor:pointer;border-bottom:1px solid var(--line);transition:background .1s}";
    h += ".qrow:hover{background:var(--hov)}";
    h += ".qrow.on{background:var(--acc-weak)}.qrow.on .qt{color:var(--acc-text);font-weight:650}";
    h += ".qrow .qn{width:26px;text-align:right;font-size:11px;color:var(--mut2);flex:none;font-variant-numeric:tabular-nums}";
    h += ".qrow .qt{flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;font-size:12.5px}";
    h += ".qrow .qp{font-size:11px;color:var(--mut2);flex:none;max-width:38%;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}";
    h += ".qrow .qdel{width:24px;height:24px;border-radius:6px;color:var(--mut2);flex:none;opacity:0;transition:.12s}";
    h += ".qrow:hover .qdel{opacity:1}.qrow .qdel:hover{background:var(--hov2);color:var(--danger)}";
    // 拖拽提示
    h += "#dropmask{position:fixed;inset:0;z-index:90;display:none;align-items:center;justify-content:center;background:rgba(8,9,12,.72);backdrop-filter:blur(2px)}";
    h += "#dropmask.on{display:flex}";
    h += "#dropmask>div{border:2px dashed var(--acc);border-radius:16px;padding:42px 64px;font-size:16px;color:var(--acc-text);background:rgba(59,130,246,.08)}";
    // 右侧抽屉（2026-10-26 C-1 修复第二处）：**默认必须 display:none**。
    //   事故：旧基础样式写的是 display:flex，而显隐只靠两条规则：
    //     · #app.noq #right{display:none}        —— 队列视图/设置页时隐藏
    //     · #app.qopen:not(.noq):not(.setmode) #right{...悬浮卡片...} —— 打开时显示
    //   但**启动瞬间 #app 既没有 noq 也没有 qopen**（JS 还没跑/刚跑完 setView），
    //   两条规则都不命中 ⟹ 落到基础样式的 display:flex + border-left，
    //   于是首屏右边凭空出现一条**直角贴边侧栏**（用户 2026-10-26 实测复现）。
    //   修法：基础态改成 display:none，只有 .qopen 才显示 —— 三态语义就此闭合：
    //     默认隐藏 → 打开时悬浮卡片 → .noq 时隐藏。
    h += "#right{display:none;grid-row:2;background:var(--bg2);border-left:1px solid var(--line);flex-direction:column;overflow:hidden}";
    h += ".rhead{display:flex;align-items:center;gap:8px;padding:10px 14px;border-bottom:1px solid var(--line);font-size:12px;font-weight:600;color:var(--txt2);flex:none;min-height:42px}";
    h += ".rhead .cnt{font-weight:400;color:var(--mut2);font-size:11px}.rbody{flex:1;overflow:auto}";
    h += ".qi{display:flex;gap:9px;padding:8px 14px;cursor:pointer;border-left:3px solid transparent;font-size:12.5px;align-items:center}";
    h += ".qi:hover{background:var(--hov)}";
    h += ".qi.on{background:var(--acc-weak);border-left-color:var(--acc);color:var(--acc-text)}";
    h += ".qi .n{color:var(--mut2);width:20px;flex:none;text-align:right;font-variant-numeric:tabular-nums;font-size:11px}";
    h += ".qi .t{flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}";
    h += ".qi .qdel{width:20px;height:20px;border-radius:4px;color:var(--mut2);opacity:0;transition:.12s;background:none;border:none;cursor:pointer;font-size:14px;line-height:1;display:flex;align-items:center;justify-content:center;flex:none}";
    h += ".qi:hover .qdel{opacity:1}.qi .qdel:hover{background:var(--hov2);color:var(--danger)}";
    h += ".ctx-menu,.qmenu{position:fixed;z-index:9999;background:var(--bg2);border:1px solid var(--line);border-radius:8px;box-shadow:0 8px 24px var(--shadow);padding:4px 0;min-width:130px;user-select:none}";
    h += ".ctx-item,.qm{padding:7px 14px;cursor:pointer;font-size:12.5px;color:var(--txt);display:flex;align-items:center;gap:8px;transition:background .1s;width:100%;text-align:left;border:none;background:none;box-sizing:border-box}";
    h += ".ctx-item:hover,.qm:hover{background:var(--hov)}.ctx-item.danger:hover,.qm[data-a=del]:hover{color:var(--danger);background:var(--hov2)}";
    h += ".qmt{padding:6px 14px 4px;font-size:11px;color:var(--mut2);overflow:hidden;text-overflow:ellipsis;white-space:nowrap;border-bottom:1px solid var(--line);margin-bottom:2px}";
    // 右栏快速设置
    h += ".set{padding:14px;display:none}.set.on{display:block}.fld{margin-bottom:14px}";
    h += ".fld label{display:block;font-size:11px;color:var(--mut);margin-bottom:5px;font-weight:500}";
    h += ".fld select,.fld input{width:100%;padding:7px 10px;border-radius:8px;border:1px solid var(--line);background:var(--field);transition:.15s;font-size:12px}";
    h += ".fld select:focus,.fld input:focus{outline:0;border-color:var(--acc)}";
    h += ".chk{display:flex;align-items:center;gap:8px;font-size:12px;color:var(--txt2);cursor:pointer;margin-bottom:11px}.chk input{width:15px;height:15px;accent-color:var(--acc)}";
    h += ".rootline{display:flex;align-items:center;gap:6px;font-size:11.5px;color:var(--mut);padding:5px 0;border-bottom:1px solid var(--line)}";
    h += ".rootline span{flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;direction:rtl;text-align:left}";
    h += ".rootline button{color:var(--mut2);font-size:15px;line-height:1;padding:0 6px}";
    h += ".rootline button:hover{color:var(--danger)}";
    // 播放条
    // 2026-10-23 用户 261023-04 #1（底栏严重错误）：现场是「控制键被推到最右、中间只有一行黄色非 bit-perfect、
    // 信号链/歌词/音量整组不见了」。根因：底栏是 3 列 grid，但 #bpBadge 作为第 4 个子项插在 .np 与 .ctr 之间，
    // grid 自动排布把 .ctr 放到第 3 列、把 .vol 挤到第 2 行（88px 行高之外 = 看不见）。
    // 修法（判据：控制组中心与底栏中心偏差 < 8px；bLyric/bChain/音量任何宽度都可见）：
    //   ① 三列改为 minmax(0,1fr) | auto | minmax(0,1fr)：左右两列严格等宽 ⟹ 中间控制组水平居中；
    //   ② bit-perfect 状态改为紧凑 chip（#bpBadge），收进右侧状态簇，不再占中间列；
    //   ③ 窄屏压缩音量条/隐藏格式徽标，但歌词、信号链、音量三件套始终保留。
    // 2026-10-25（排版协调）：底栏原来**贴死在窗口最底**（只有左右 padding，底部 0），
    // 内容在 88px 行里垂直居中后离下沿只有几像素，观感像被裁掉一截。
    // 现在把整条底栏**上移**并做成浮动条：左右下各留 10px（8~12px 区间），圆角 + 细边框 + 低饱和阴影，
    // 与 mac 原生窗口的"内容不贴边"观感一致；三列仍是 minmax(0,1fr)|auto|minmax(0,1fr) ⟹ 横向绝不溢出。
    // 2026-10-25（Apple Music 风格重构）：底栏从"贴底满宽条"改成**悬浮毛玻璃播放胶囊**——
    //   · position:fixed 悬浮在内容之上（不再占网格行 ⟹ 侧栏可以真正通顶到底）；
    //   · left 从侧栏右缘 +24px 起、right 24px 止，max-width 1080px 居中 ⟹ 与内容区同宽；
    //   · backdrop-filter:blur(32px) saturate(190%) + 半透明 --barbg ⟹ 专辑封面滚过去会被柔化成色块；
    //   · 三列 minmax 模板：左（封面+曲名）/ 中（控制组，天然居中）/ 右（状态+音量），
    //     左右两列等权 ⟹ 中间控制组始终在胶囊正中（沿用 261023-04 #1 的判据）。
    // 2026-10-26 B-6 回归修复（用户：「底栏排版甚至都没有之前好」）：
    //   上一轮把左列 180px→230px 想解决"文字挤"，实测**方向错了**：
    //   · 长曲名真正的溢出原因不是列窄，而是 `.np` 用了 `justify-self:start`
    //     ⟹ 这个网格项按 **max-content** 撑开，实测宽 658px（列只有 376px），
    //       直接压住中间控制组（`.keys` 左边缘 854 < np 右边缘 1008）。
    //   · 加宽左列反而进一步压缩中间控制组，所以"更差"。
    //   修法（已用 headless Edge 实测验证）：
    //     ① 列宽恢复基线 minmax(180px,1.1fr) —— 与 743cd5f 一致；
    //     ② `.np` 改 `justify-self:stretch` + `overflow:hidden`
    //        ⟹ 宽度锁死在列内（382px），长文本在自己的框里截断，不再压控制组；
    //     ③ 文本截断交给已有的 `.t1/.t2` ellipsis（它们本来就有）。
    h += ".bar{position:fixed;left:calc(var(--sidew) + 24px);right:24px;bottom:14px;height:66px;max-width:1120px;margin:0 auto;z-index:15;display:grid;grid-template-columns:minmax(180px,1.1fr) minmax(280px,1.6fr) minmax(180px,1.1fr);align-items:center;gap:14px;padding:0 18px;border-radius:16px;background:var(--barbg);backdrop-filter:blur(32px) saturate(190%);-webkit-backdrop-filter:blur(32px) saturate(190%);border:1px solid var(--bar-border);box-shadow:var(--bar-shadow);box-sizing:border-box;min-width:0}";
    h += ".np{display:flex;align-items:center;gap:11px;min-width:0;justify-self:stretch;overflow:hidden;cursor:pointer;border-radius:10px;padding:4px 6px;margin-left:-6px;transition:.14s}";
    h += ".np:hover{background:var(--hov)}";
    // Apple Music 的迷你封面是 44px 圆角方图（不是 56px）
    h += ".cv2{width:44px;height:44px;border-radius:8px;flex:none;background:var(--cvbg) center/cover no-repeat;border:1px solid var(--line);box-shadow:0 3px 12px var(--shadow)}";
    h += ".np .tx{min-width:0}.np .t1{font-size:13px;font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;color:var(--txt)}";
    h += ".np .t2{font-size:11px;color:var(--mut);white-space:nowrap;overflow:hidden;text-overflow:ellipsis;margin-top:2px}";
    // 2026-10-26（用户截图：底栏 4 行文字挤成一团）：Apple Music 的底栏左侧只有**两行**
    //（曲名 + 艺术家），技术信息不放这里。nps / npNextTrack 的 DOM 与赋值逻辑全部保留
    //（大量代码在写它们），只用 CSS 隐藏，不再占行。采样率仍由右侧 #fmt 显示，信息不丢。
    // 2026-10-26 F-4：更新徽标配色走主题变量（三套主题 × apple/classic 都可读）
    h += "#updateBadge{color:var(--warn);border-color:var(--warn);background:transparent;font-weight:600}";
    h += "#updateBadge:hover{background:var(--hov)}";
    h += ".np .boring{display:none!important}";
    // .tx 必须是可收缩的 flex 列，否则长曲名会把整列撑开、把封面挤出卡片
    // ⚠️ flex:1 不可省：.np 是 flex 行，.tx 若没有 flex-grow 会缩到 min-content（实测只有 244px，
    //    而整列可用 376px）⟹ 跑马灯会把"本来放得下的标题"误判成溢出。
    h += ".np .tx{display:flex;flex-direction:column;justify-content:center;flex:1 1 auto;min-width:0;overflow:hidden}";
    // 2026-10-26 F-1 / B-3（用户明确要求：「底下的那个文字不能用滚动文字吗」）：
    //   底栏两行文本（曲名 / 艺术家）**超长时改为横向跑马灯**，不再用 ellipsis 截断。
    //   设计要点：
    //     · 只在真的溢出时启动（脚本量 scrollWidth > clientWidth），否则完全静止 ——
    //       无脑滚动会让"短标题"也晃来晃去，比截断更难看；
    //     · 时长按溢出距离算（约 40px/s），短文本不会一闪而过；
    //     · hover 暂停（Apple Music 的行为：想看全就悬停）；
    //     · 用 alternate 往返而不是瞬间跳回 —— 循环 marquee 的"跳回"很刺眼；
    //     · 不用已废弃的 <marquee> 标签。
    //   实现：.mq 是裁剪视口，.mqi 是实际滚动的内容；由 ui_script.h 的 mqMount() 注入并同步文本
    //   （用 MutationObserver 监听，因此所有既有的 textContent 赋值点都不用改）。
    //   ⚠️ .mq 必须是 **block + width:100% + min-width:0**：
    //      实测 inline 元素只包住内容宽度（244px 而不是整列），可用宽度就会被算小 ⟹ 误判溢出。
    h += ".np .tx>.t1,.np .tx>.t2{min-width:0;max-width:100%}";
    h += ".np .mq{display:block;width:100%;max-width:100%;min-width:0;overflow:hidden}";
    h += ".np .mq>.mqi{display:inline-block;white-space:nowrap;will-change:transform}";
    h += ".np .mq.mqon>.mqi{animation:mqscroll var(--mqdur,9s) linear infinite alternate}";
    h += ".np:hover .mq.mqon>.mqi{animation-play-state:paused}";
    h += "@keyframes mqscroll{from{transform:translateX(0)}to{transform:translateX(var(--mqdist,0px))}}";
    h += "@media (prefers-reduced-motion:reduce){.np .mq.mqon>.mqi{animation:none}}";
    // 中间控制+进度：display: flex; flex-direction: column; align-items: center; gap: 3px; width: 100%; max-width: 440px; justify-self: center;
    h += ".ctr{display:flex;flex-direction:column;align-items:center;gap:3px;width:100%;max-width:440px;justify-self:center}.keys{display:flex;align-items:center;gap:6px}";
    // bit-perfect 状态 chip（#bpBadge）：紧凑小标签，颜色区分态；空态不占位。
    // 颜色全部走主题变量：--ok-text / --warn / --bp-direct / --acc（三套主题各一份，浅色底也够对比度）。
    // 2026-10-26 B-4：两态 → 六态，新增 .bp-up（三种升频方向共用一套冷色）。
    //   为什么升频不按方向分三种颜色：底栏本来就挤，而且"升频"这件事用户只关心
    //   「有没有动数据」—— 动的方向写在文本里（PCM-PCM / PCM-DSD / DSD-DSD），不靠颜色记。
    //   绿（bp-yes）= 逐位一致、橙（bp-no）= 有改动但没升频、紫（bp-direct）= 1-bit 直通、
    //   主题色（bp-up）= 升频。四类互不撞色。
    h += "#bpBadge{display:none;align-items:center;font-size:9.5px;font-weight:700;letter-spacing:.4px;padding:2px 7px;border-radius:5px;border:1px solid var(--line);background:var(--hov);white-space:nowrap;line-height:1.5}";
    h += "#bpBadge.bp-yes{display:inline-flex;color:var(--ok-text);border-color:var(--ok-line);background:var(--ok-bg)}";
    h += "#bpBadge.bp-no{display:inline-flex;color:var(--warn);border-color:currentColor;background:var(--hov)}";
    h += "#bpBadge.bp-direct{display:inline-flex;color:var(--bp-direct);border-color:currentColor;background:var(--hov)}";
    h += "#bpBadge.bp-up{display:inline-flex;color:var(--acc);border-color:currentColor;background:var(--hov)}";
    h += "#bpBadge.bp-idle{display:inline-flex;color:var(--mut);border-color:var(--line);background:var(--hov)}";
    // 窄屏：胶囊的左右起点跟着侧栏一起收（1240px 档侧栏是 200px），控制组只压缩不隐藏 ——
    // 歌词/信号链/音量三件套必须始终在（261023-04 #1 的判据）。
    h += "@media (max-width:1400px){.bar{gap:12px}.vol{gap:6px}.vol input[type=range]{width:76px;min-width:48px;flex:0 1 auto}}";
    h += "@media (max-width:1240px){.bar{left:calc(var(--sidew) + 18px);right:18px}}";
    h += "@media (max-width:1180px){.bar{gap:10px;padding:0 14px}.vol{gap:6px}.vol input[type=range]{width:64px}#fmt{display:none}}";
    h += ".rbody{padding-bottom:92px}";
    // ---------- 界面风格切换：classic（经典 Hi-Fi 工作台 / DSH-Roon 布局） ----------
    // 用户 2026-10-25：「可以在设置里切换 ui」。
    // 默认 data-uistyle=apple 为 Apple Music 风格（通顶侧栏 + 珊瑚红图标 + 底部徽标 + 悬浮播放胶囊 + 海报推荐页）；
    // 切到 data-uistyle=classic 时恢复经典工作台风格（蓝紫强调色 + 侧栏顶部品牌区 + 沉底贯通播放栏 + 经典居中卡片）。
    h += "html[data-uistyle=classic]{--line:rgba(255,255,255,.07);--line2:rgba(255,255,255,.12);--hov:rgba(255,255,255,.05);--hov2:rgba(255,255,255,.10);--field:rgba(255,255,255,.06);--crumb:rgba(8,9,12,.94);--txt:#e8ecf4;--txt2:#c3cad6;--mut:#8b94a3;--mut2:#6b7482;--cvbg:#141821;--phbg:linear-gradient(135deg,#1a2030,#0d111a);--ph-txt:rgba(255,255,255,.14);--shadow:rgba(0,0,0,.55);--track:rgba(255,255,255,.10);--toast:rgba(14,17,24,.97);--bar-border:rgba(255,255,255,.09);--bar-shadow:0 10px 30px rgba(0,0,0,.5),0 1px 6px rgba(0,0,0,.35);--ok:#22c55e;--ok-bg:rgba(34,197,94,.14);--ok-line:rgba(34,197,94,.30);--ok-text:#4ade80;--warn:#f59e0b;--danger:#ef4444;--bp-direct:#a78bfa;--r-lg:12px;--r-md:9px;--r-sm:7px;--sh1:0 1px 2px var(--shadow);--sh2:0 12px 30px -18px var(--shadow);--sidew:226px;--bg:#08090c;--bg2:#0c0e13;--bg3:#11141b;--topbg:#08090c;--barbg:linear-gradient(180deg,#11141b,#0a0c10);--acc:#3b82f6;--acc2:#8b5cf6;--acc-weak:rgba(59,130,246,.16);--acc-text:#9dc0ff;--nav-on:linear-gradient(90deg,rgba(59,130,246,.24),rgba(59,130,246,.04));--nav-on-text:#cfe0ff;--peq-hd:#11141b;--peq-r1:#08090c;--peq-r2:#0c0e13}";
    h += "html[data-uistyle=classic][data-theme=light]{--line:rgba(15,23,42,.10);--line2:rgba(15,23,42,.16);--hov:rgba(15,23,42,.04);--hov2:rgba(15,23,42,.08);--field:rgba(15,23,42,.035);--crumb:rgba(244,246,249,.96);--txt:#111827;--txt2:#374151;--mut:#6b7280;--mut2:#9ca3af;--cvbg:#e8ecf2;--phbg:linear-gradient(135deg,#e6ebf3,#d3dae5);--ph-txt:rgba(15,23,42,.14);--shadow:rgba(15,23,42,.14);--track:rgba(15,23,42,.10);--toast:rgba(255,255,255,.98);--bar-border:rgba(15,23,42,.10);--bar-shadow:0 10px 28px rgba(15,23,42,.10),0 1px 5px rgba(15,23,42,.06);--ok:#16a34a;--ok-bg:rgba(22,163,74,.12);--ok-line:rgba(22,163,74,.28);--ok-text:#15803d;--warn:#d97706;--danger:#dc2626;--bp-direct:#7c3aed;--bg:#f4f6f9;--bg2:#ffffff;--bg3:#eef1f6;--topbg:#f4f6f9;--barbg:linear-gradient(180deg,#ffffff,#f0f3f8);--acc:#2563eb;--acc2:#7c3aed;--acc-weak:rgba(37,99,235,.12);--acc-text:#1d4ed8;--nav-on:linear-gradient(90deg,rgba(37,99,235,.13),rgba(37,99,235,.02));--nav-on-text:#1e40af;--peq-hd:#eef1f6;--peq-r1:#f4f6f9;--peq-r2:#ffffff}";
    h += "html[data-uistyle=classic][data-theme=blue]{--line:rgba(13,110,253,.14);--line2:rgba(13,110,253,.22);--hov:rgba(13,110,253,.06);--hov2:rgba(13,110,253,.12);--field:rgba(13,110,253,.045);--crumb:rgba(233,242,255,.96);--txt:#0b2545;--txt2:#1e3a5f;--mut:#5b7189;--mut2:#8aa0b8;--cvbg:#dbe9fc;--phbg:linear-gradient(135deg,#d8e8fd,#c2d8f5);--ph-txt:rgba(11,37,69,.14);--shadow:rgba(13,58,120,.16);--track:rgba(13,110,253,.12);--toast:rgba(247,251,255,.98);--bar-border:rgba(13,110,253,.16);--bar-shadow:0 10px 28px rgba(13,58,120,.12),0 1px 5px rgba(13,58,120,.06);--ok:#0d9488;--ok-bg:rgba(13,148,136,.12);--ok-line:rgba(13,148,136,.28);--ok-text:#0f766e;--warn:#b45309;--danger:#dc2626;--bp-direct:#6d28d9;--bg:#e9f2ff;--bg2:#f7fbff;--bg3:#dcebfe;--topbg:#e9f2ff;--barbg:linear-gradient(180deg,#f7fbff,#e4f0ff);--acc:#0d6efd;--acc2:#3b9bff;--acc-weak:rgba(13,110,253,.13);--acc-text:#0b5ed7;--nav-on:linear-gradient(90deg,rgba(13,110,253,.16),rgba(13,110,253,.02));--nav-on-text:#0a58ca;--peq-hd:#dcebfe;--peq-r1:#e9f2ff;--peq-r2:#f7fbff}";
    h += "html[data-uistyle=classic] #app{grid-template-rows:52px minmax(0,1fr) 86px}";
    h += "html[data-uistyle=classic] .side{grid-row:1/3}";
    h += "html[data-uistyle=classic] .side-top{order:-2}";
    h += "html[data-uistyle=classic] .side-brand{order:-1;margin-top:0;margin-bottom:6px;padding:6px 10px 12px;border-top:0;border-bottom:1px solid var(--line)}";
    h += "html[data-uistyle=classic] .side-brand .logo{border-radius:9px}";
    h += "html[data-uistyle=classic] .side .nav svg{color:currentColor}";
    h += "html[data-uistyle=classic] .top{height:52px;padding:0 18px 0 22px}";
    h += "html[data-uistyle=classic] .ptitle{font-size:15px;font-weight:650;letter-spacing:0}";
    h += "html[data-uistyle=classic] .main{padding-bottom:0}";
    h += "html[data-uistyle=classic] .bar{position:static;grid-column:1/-1;grid-row:3;max-width:none;height:86px;margin:0;border-radius:0;border:0;border-top:1px solid var(--line);box-shadow:none;padding:0 18px 8px}";
    h += "html[data-uistyle=classic] .cv2{width:52px;height:52px;border-radius:9px}";
    h += "#bRep{position:relative}";
    // 正在播放整页（2026-10-23 用户 261023-04 #5：仍有黑边框）
    // 根因更正：1.3.8 的「负 inset + padding 补偿」在几何上不可能盖住那条缝 ——
    //   #npPage 是 WebView 内的覆盖层，CSS 只能超出**页面视口**，超不出 WebView 控件本身；
    //   而 launcher 为了让 WM_NCHITTEST 拿到边缘缩放热区，把 WebView 内缩了 kBandInset(5 逻辑像素)，
    //   这条边带由宿主用主题 --bg 上色，WebView 永远盖不到它。不同 DPI 下边带是 5~8 物理像素，
    //   页面边缘却仍是模糊封面的彩色像素 ⟹ 视觉上就是一圈黑框。
    // 现在的修法：让页面**最外圈像素自己等于 --bg**（8px 纯色 + 64px 柔和内阴影形成暗角），
    //   宿主边带与 --bg 逐字节同色（launcher.cpp 的 kBgDark/kBgLight/kBgBlue 与 ui_page 的 --bg 一致），
    //   接缝两侧颜色差 ≈ 0，任何 DPI/窗口尺寸都看不出来；缩放热区仍由宿主边带保留，不受影响。
    h += "#npPage{position:fixed;inset:0;z-index:70;display:none;background:var(--bg);overflow:hidden}";
    h += "#npPage.on{display:block}";
    // 边带同色暗角：最外 8px 纯 --bg（覆盖宿主 5~8 物理像素的边带），再向内 64px 柔和过渡。
    // 用「8px 实心边框 + 内阴影」而不是两层 box-shadow：边框像素是纯 --bg（逐像素实测 08090C），
    // 保证宿主 5px 边带与页面外圈逐字节同色；内阴影从边框内侧开始做暗角渐隐。
    // 2026-10-24（用户实机：这条"同色外圈 + 暗角"反而变成明显的黑边过渡）：
// 宿主已改为 WebView 满幅（launcher kBandInset=0），页面不需要再遮任何边带 → 整块删除。
h += "#npPage .npedge{display:none}";
    // 拖拽条：贴顶 34px，透明，不挡下方内容（z-index 高于背景、低于关闭按钮）
    h += "#npPage .npgrip{position:absolute;top:0;left:0;right:0;height:34px;z-index:5;cursor:grab;background:transparent}";
    h += "#npPage .npgrip:active{cursor:grabbing}";
    // 1.1.4-beta6（审计 L5）：模糊背景原来直接挂在 #npPage 上，inset:-60px + scale(1.08)
    // 让它的**变换后边界**超出页面约 8%，把 #npPage.scrollWidth 撑到 视口+106~128px
    //（视觉上被 overflow:hidden 裁掉，但仍是"看不见的横向溢出"，UI 审计会判红）。
    // 修法：给背景单独一层 overflow:hidden 的裁剪容器，超出部分由容器裁掉，不再计入页面滚动区。
    h += ".npbgwrap{position:absolute;inset:0;overflow:hidden;pointer-events:none}";
    h += ".npbg{position:absolute;inset:-60px;background-size:cover;background-position:center;filter:blur(64px) saturate(1.15) brightness(.38);transform:scale(1.08)}";
    h += ".npveil{position:absolute;inset:0;background:linear-gradient(180deg,rgba(8,9,12,.35),rgba(8,9,12,.82))}";
    // 三段式网格（261024-01 #3b 基础；1.1.4-beta4 改「左右竖栏对称」）：
    //   行1 封面+标题 / 行2「左竖栏 音频分析 ┃ 中 歌词 ┃ 右竖栏 AI 整理」/ 行3 控制区。
    //   1.1.4-beta4：音频分析从「行3 整行通栏」移进 .npbody 的左竖栏，与右竖栏「AI 整理」
    //   **等宽对称**。.npbody 三列 minmax(0,1fr) | minmax(0,2fr) | minmax(0,1fr)：
    //   左右等宽 W1=W3 ⟹ 中列中心 W1+gap+W2/2 == 容器中心 (2W1+2gap+W2)/2，
    //   所以歌词恒居中于页面，**无论两侧内容显隐/长短**（用户硬约束，靠数学不靠肉眼）。
    //   三列用显式 grid-column/grid-row 固定：某列 display:none 时其它列不串位。
    //   #npAnal 竖栏铺满行2 高度、卡片区内部单列滚动；控制区永远留在屏幕内。
    //   几何判据见 tools/check_114_analysis_ui.js（A1 三行/三列 + A16 对称与居中）。
    //   1.1.4-beta6（用户要求）：左右竖栏都能**完全隐藏**（display:none，不留残条/半透明底）。
    //     开关在右上角（#npAnalToggle / #npRailToggle，状态记 localStorage），每个面板头部也有隐藏键。
    //     单侧隐藏时仍保留三列模板（隐藏列留空）⟹ 歌词继续严格居中于页面（沿用 beta4 用户硬约束）；
    //     两侧同时隐藏时中列占满整行，歌词仍居中（单列时容器中心 == 页面中心）。
    // 1.1.4-beta9（用户反馈，附截图）：「左右侧窗口在放大状态下，没有同时变换到窗口的
    //   最左侧最右侧，这两个窗口需要一直贴在最左侧最右侧，无论窗口的具体大小」。
    //   根因：整页网格 max-width:1240px + margin:0 auto —— 窗口宽于 1240 时整块内容居中，
    //   两侧留白随窗口线性增长（旧版实测左栏左缘：1280 档 60px、1576 档 208px、
    //   1920 档 380px、2560 档 700px），竖栏跟着内容块往里缩，视觉上就是"没有贴边"。
    //   修法：网格不再限宽、不再自动居中；左右只留一个**全宽度恒定**的小边距
    //   --npgut（16px），不随窗口大小变化 ⟹ 两栏在任何宽度下都贴住窗口最左/最右。
    //   2026-11-08 用户第二轮反馈「不能 0px 0px 的视觉效果太差了」：0px 会让面板卡片
    //   直接抵住窗口边线，圆角与描边被窗框切掉，所以保留 16px 这段视觉呼吸位；
    //   关键是这个边距**恒定**，不是以前那种随窗口放大线性增长的居中留白。
    //   两栏自身 max-width:340px 封顶、各自贴住外侧列缘（见 #npAnal/#npRail），
    //   列模板仍是 1fr|2fr|1fr（左右等宽）⟹ 歌词中心 == 页面中心这条 beta4 硬约束不动。
    h += ":root{--npgut:16px}";
    h += ".npgrid{position:relative;z-index:2;height:100%;display:grid;grid-template-rows:auto minmax(0,1fr) auto;gap:18px;padding:44px var(--npgut) 18px;box-sizing:border-box}";
    // 无歌词：1.1.4-beta6 起不再把整列 display:none（那会在页面正中留一大块空白，看起来像排版错乱），
    // 改为保留列并显示居中的「暂无歌词」提示（.nplyric2.empty 已经负责垂直居中）。
    h += ".npgrid.nolyric #npLyric{display:block}";
    // 行2：左竖栏（音频分析）| 中（歌词，恒居中）| 右竖栏（AI 整理），左右等宽对称。
    h += ".npbody{display:grid;grid-template-columns:minmax(0,1fr) minmax(0,2fr) minmax(0,1fr);gap:18px;min-height:0;align-items:stretch}";
    // 1.1.4-beta9：两栏贴住**列的外侧**（左栏靠左、右栏靠右），窗口放大时列跟着变宽，
    //   但栏本身不被拉成薄饼 —— max-width:340px 封顶（旧版 1240px 内容块下实测 281px，
    //   340 是本机 2560 档仍不被拉宽的合理上限，也与 .nprailcard 的内边距观感一致）。
    //   两端贴着列缘 ⟹ 无论窗口多宽，左栏左缘 == 页面左内边距、右栏右缘 == 页面右内边距。
    h += "#npAnal{grid-column:1;grid-row:1;justify-self:start;width:100%;max-width:340px}";
    h += "#npLyric{grid-column:2;grid-row:1}";
    h += "#npRail{grid-column:3;grid-row:1;justify-self:end;width:100%;max-width:340px}";
    h += ".nprail{display:block;min-height:0}";
    h += ".nprail.on{display:block}";
    // 行1（封面+标题）跟着竖栏一起贴边：用户截图里封面左缘与左栏左缘本来就对齐，
    //   只让栏贴边而封面留在中间会把这个对齐拆开（1576 档封面 208、左栏 40）。
    //   标题区是 minmax(0,1fr) 且文本左对齐 ⟹ 封面贴左、标题跟在封面右边，右侧自然留白。
    h += ".nphero{width:100%}";
    // 行3（进度+控制）仍旧限宽 1160px 居中：横跨两千多像素的进度条既难拖也不好看，
    //   而控制键居中本来就是用户 261024-01 #3b 的硬要求（时间/控制/音量同一行、键在正中）。
    h += ".npctl2{width:100%;max-width:1160px;margin-left:auto;margin-right:auto}";
    // 1.1.4-beta6：左右竖栏完全隐藏。隐藏时不占位也不留边条；
    // 单侧隐藏保留空列（歌词恒居中），双侧隐藏时歌词列占满整行。
    h += ".npgrid.noanal #npAnal{display:none}";
    h += ".npgrid.norail #npRail{display:none}";
    h += ".npgrid.nopanels .npbody{grid-template-columns:minmax(0,1fr)}";
    h += ".npgrid.nopanels #npLyric{grid-column:1}";
    // 资料卡（1.1.4-beta6 重做）：右竖栏从"只有一排药丸"变成"每栏一张小卡 + 精简已整理内容"。
    // 用户原话：「右边那个 AI 资料面板内容太空了，每个栏目都要在面板上显示精简的已整理资料」。
    // 卡片沿用左竖栏的浮卡视觉（圆角 / 半透明白 / 细描边 / blur）⟹ 左右两栏是同一套设计语言。
    h += ".nprailcard{display:flex;flex-direction:column;gap:8px;padding:10px;border-radius:14px;background:rgba(255,255,255,.045);border:1px solid rgba(255,255,255,.08);backdrop-filter:blur(8px);min-width:0;min-height:0;height:100%;box-sizing:border-box;overflow:hidden}";
    h += ".nprailhead{display:flex;align-items:center;gap:8px;flex:none;min-width:0}";
    h += ".nprailcap{font-size:9.5px;letter-spacing:1.5px;color:var(--mut2);font-weight:700;flex:1 1 auto;padding:0 2px}";
    h += ".nprailhide{width:22px;height:22px;border-radius:50%;display:grid;place-items:center;color:var(--mut2);flex:none;transition:.13s}";
    h += ".nprailhide:hover{background:var(--hov2);color:var(--txt)}";
    h += ".npchipwrap{display:flex;flex-direction:column;align-items:stretch;gap:6px;min-height:0;flex:1 1 auto;overflow:auto;scrollbar-width:thin}";
    h += ".npchipwrap::-webkit-scrollbar{width:6px}";
    h += ".npchipwrap::-webkit-scrollbar-thumb{background:var(--line);border-radius:3px}";
    // 单个栏目卡：第一行「类型 + 状态点 + 状态文字」，下面 1~2 行精简内容（优先 AI 整理字段，缺失时用本地事实）。
    h += ".npchip{display:flex;flex-direction:column;align-items:stretch;gap:2px;padding:8px 10px 9px;border-radius:11px;font-size:12px;color:var(--mut);background:rgba(255,255,255,.03);border:1px solid rgba(255,255,255,.06);cursor:pointer;transition:.14s;line-height:1.45;text-align:left;min-width:0}";
    h += ".npchip:hover{color:var(--txt);background:rgba(255,255,255,.09);border-color:rgba(255,255,255,.14)}";
    h += ".npchip.on{color:var(--txt);background:var(--acc-weak);border-color:var(--acc-weak)}";
    h += ".npchip-top{display:flex;align-items:center;gap:7px;min-width:0}";
    h += ".npchip-name{font-size:11.5px;font-weight:700;letter-spacing:.4px;color:var(--txt2);flex:1 1 auto;white-space:nowrap;min-width:0;overflow:hidden;text-overflow:ellipsis}";
    h += ".npchip.on .npchip-name{color:var(--acc-text)}";
    h += ".npchip-st{font-size:9.5px;color:var(--mut2);flex:none;white-space:nowrap;font-weight:600}";
    h += ".npchip-p1{font-size:11.5px;color:var(--txt2);min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}";
    h += ".npchip-p2{font-size:10.5px;color:var(--mut2);min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}";
    h += ".npchip-p1.mut{color:var(--mut2)}";
    h += ".npchipwrap[data-detail=\"1\"] .npchip-p1{white-space:normal;display:-webkit-box;-webkit-box-orient:vertical;-webkit-line-clamp:5;line-clamp:5;line-height:1.35;overflow:hidden;word-break:break-word}";
    h += ".npchipwrap[data-detail=\"1\"] .npchip-p2{white-space:normal;display:-webkit-box;-webkit-box-orient:vertical;-webkit-line-clamp:2;line-clamp:2;line-height:1.35;overflow:hidden}";
    h += ".nprailempty{font-size:10.5px;line-height:1.6;color:var(--mut2);padding:2px 4px 4px;white-space:normal}";
    // 资料来源脚注：只有 AI 整理才有引用；这行不参与滚动内容，固定在卡片底部
    h += ".nprailsrc{margin-top:auto;font-size:9.5px;color:var(--mut2);padding:0 4px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}";
    h += "html[data-theme=light] .npchip,html[data-theme=blue] .npchip{background:rgba(15,23,42,.03);border-color:rgba(15,23,42,.08)}";
    h += "html[data-theme=light] .npchip:hover,html[data-theme=blue] .npchip:hover{background:rgba(15,23,42,.06);border-color:rgba(15,23,42,.14)}";
    h += "html[data-theme=light] .npchip.on,html[data-theme=blue] .npchip.on{background:var(--acc-weak);border-color:var(--acc-weak)}";
    // 261024-02 #5：单曲页「推送到设备」按钮（和元数据芯片同一行；投放中高亮）
    h += ".npcast{display:inline-flex;align-items:center;gap:0;font-size:11.5px;padding:4px 10px;border-radius:12px;background:var(--bg3);color:var(--txt2);border:1px solid var(--line);cursor:pointer;transition:.15s;white-space:nowrap}";
    h += ".npcast:hover{background:var(--hov);color:var(--txt);border-color:var(--acc)}";
    h += ".npcast.on{background:var(--ok-bg);color:var(--ok-text);border-color:var(--ok-line);font-weight:600}";
    h += "#castBadge{display:none;align-items:center;color:var(--ok-text);border-color:var(--ok-line);background:var(--ok-bg);cursor:default}";
    // 设备选择浮层
    h += ".castpick{display:flex;flex-direction:column;gap:6px}";
    h += ".castpick-row{display:flex;flex-direction:column;align-items:flex-start;gap:2px;text-align:left;padding:10px 12px;border-radius:10px;border:1px solid var(--line);background:var(--bg3);cursor:pointer;transition:.14s;width:100%}";
    h += ".castpick-row:hover{border-color:var(--acc);background:var(--hov)}";
    h += ".castpick-row.active{border-color:var(--acc);background:var(--hov);box-shadow:0 0 0 1.5px var(--acc)}";
    h += ".castpick-row .cpn{font-size:13px;font-weight:600;color:var(--txt)}";
    h += ".castpick-row .cph{font-size:11px;color:var(--mut2)}";
    h += ".cast-actions{display:flex;gap:10px;margin-top:12px;justify-content:flex-end}";
    // 261024-04 #7：自动加载的一行状态（后台整理中 / 失败可点击重试）
    h += ".nprailhint{font-size:10.5px;line-height:1.5;color:var(--mut2);padding:3px 2px 0}";
    h += ".nprailhint .nprailerr{color:var(--warn);cursor:pointer}";
    h += ".nprailhint .nprailerr:hover{text-decoration:underline}";
    h += ".nprailhint .nprailbusy{color:var(--mut2)}";
    h += ".npchip .dot{width:5px;height:5px;border-radius:50%;background:currentColor;opacity:.4;flex:none;transition:.2s}";
    h += ".npchip.ok .dot{background:var(--ok);opacity:1}";
    h += ".npchip.busy .dot{animation:npdot 1.1s ease-in-out infinite}";
    h += ".npchip.err .dot{opacity:.9;background:var(--warn)}";
    h += "@keyframes npdot{0%,100%{opacity:.25}50%{opacity:1}}";
    h += "@media (prefers-reduced-motion:reduce){.npchip.busy .dot{animation:none}}";
    // 资料浮层（1.1.4-beta6 重做「弹窗效果」）：旧版是贴边整条深色板 + 直角 + 半透明遮罩，
    // 和 App 自己的卡片弹窗（#modal .mcard：18px 圆角 / 浮起阴影 / --bg2 卡面 / 同字号）不是
    // 同一套视觉语言 —— 用户原话「点击这个面板的选项之后的弹窗效果也不符合当前程序美术风格」。
    // 现在改成**悬浮卡片**：四周留 14px、18px 圆角、与 .mcard 同源的卡面/描边/阴影/标题字号，
    // 打开时同时滑入 + 淡入；宽度收敛到 min(430px,44vw)，不再占掉半屏。
    h += ".npdrawerbg{position:absolute;inset:0;z-index:5;background:rgba(0,0,0,.30);-webkit-backdrop-filter:blur(2px);backdrop-filter:blur(2px);opacity:0;pointer-events:none;transition:opacity .22s}";
    h += ".npdrawerbg.on{opacity:1;pointer-events:auto}";
    h += ".npdrawerclip{position:absolute;inset:0;z-index:6;overflow:hidden;pointer-events:none}";
    h += ".npdrawer{position:absolute;top:14px;right:14px;bottom:14px;z-index:6;width:min(430px,44vw);display:flex;flex-direction:column;background:var(--bg2);border:1px solid var(--line2,var(--line));border-radius:18px;box-shadow:0 28px 80px rgba(0,0,0,.42);overflow:hidden;pointer-events:auto;transform:translateX(calc(100% + 26px));opacity:0;visibility:hidden;transition:transform .26s cubic-bezier(.2,.8,.2,1),opacity .18s ease,visibility .26s}";
    h += ".npdrawer.on{transform:none;opacity:1;visibility:visible}";
    h += ".npdhead{display:flex;align-items:center;gap:9px;padding:15px 16px 13px;border-bottom:1px solid var(--line);flex:none;min-width:0;background:var(--bg2)}";
    h += ".npdkicker{font-size:9.5px;letter-spacing:1.2px;font-weight:700;color:var(--acc-text);background:var(--acc-weak);border-radius:6px;padding:2px 7px;flex:none}";
    h += ".npdname{font-size:14px;font-weight:650;letter-spacing:-.2px;color:var(--txt);min-width:0;flex:1 1 auto;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}";
    h += ".npdstat{font-size:10.5px;color:var(--mut2);flex:none;white-space:nowrap}";
    h += ".npdclose{width:26px;height:26px;border-radius:50%;display:grid;place-items:center;color:var(--mut);flex:none;transition:.13s;background:var(--hov)}";
    h += ".npdclose:hover{background:var(--hov2);color:var(--txt)}";
    // 浮层正文：与设置页/资料页同一套字段网格（.efields / .efrow）；顶部一行「AI 整理 + 状态」小标。
    h += ".npdcap{display:flex;align-items:center;gap:8px;font-size:10px;letter-spacing:1.2px;font-weight:700;color:var(--mut2);margin-bottom:10px;text-transform:uppercase}";
    h += ".npdcap .sp{flex:1}";
    h += ".npdcap .npdcapst{letter-spacing:0;text-transform:none;font-weight:600;font-size:10.5px;color:var(--mut2)}";
    h += ".npdbody .efields{gap:11px 18px}";
    h += ".npdbody .efrow .vl{line-height:1.66}";
    h += "@media (max-width:1100px){.npdrawer{width:min(430px,52vw)}}";
    h += ".nphero{display:grid;grid-template-columns:auto minmax(0,1fr);gap:26px;align-items:center;min-height:0}";
    h += ".npcover{height:clamp(132px,24vh,236px)}";
    h += ".npcover img{height:100%;width:auto;aspect-ratio:1/1;object-fit:cover;border-radius:14px;box-shadow:0 24px 70px rgba(0,0,0,.6);display:block}";
    h += ".npinfo{min-width:0}";
    h += ".npkind{font-size:10px;letter-spacing:1.6px;color:var(--mut2);font-weight:600;margin-bottom:8px}";
    h += ".nptitleline{display:flex;align-items:center;gap:10px;min-width:0}";
    h += ".nptit{font-size:clamp(19px,2.6vh,27px);font-weight:700;line-height:1.3;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}";
    h += ".npsub{font-size:13px;color:var(--mut);margin-top:8px;line-height:1.6;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}";
    h += ".npmline{display:flex;align-items:center;gap:6px;flex-wrap:wrap;margin-top:10px;min-height:22px}";
    // 时长行的 "/" 必须与下面播放键的中心严格对齐（用户 2026-10-22 UI3）。
    // 为什么「整行居中」不够：播放键两侧按钮数不同（左 2 右 2 但按钮宽度不同），
    // 更早的版本整行 flex 居中时播放键本身并不在容器正中 —— 那正是用户看到
    // 「/ 没有跟播放键对齐」的原因（第十二轮改成"居中"只解决了整行，没解决这一层）。
    // 现在的做法：时长行与播放键行【共用同一条 3 列网格 + 同一个宽度】，
    //   列 = 1fr | auto | 1fr。
    //   左右 1fr 由网格保证严格等宽 ⟹ 中间列的水平中心 == 容器水平中心；
    //   时长行的 "/" 放在中间列，播放键也放在中间列 ⟹ 两者中心必然重合。
    // 宽度必须两边一样（都取 --npctl-w），否则两个容器中心不同，对齐又跑了。
    // 整页控制组宽度：261024-01 起控制键与时间/音量同处一行 ⟹ 必须收窄（旧 70vw 在新布局里会溢出）
    h += ":root{--npctl-w:min(460px,40vw)}";
    h += ".npkeys{display:grid;grid-template-columns:1fr auto 1fr;align-items:center;gap:14px;width:var(--npctl-w)}";
    h += ".npkeys .grp{display:flex;align-items:center;gap:14px}";
    h += ".npkeys .grp.l{justify-content:flex-end}.npkeys .grp.r{justify-content:flex-start}";
    // 261024-01 #3b：时间不再是"当前 x:xx / 总时长 y:yy"两条对称列（那是上下堆叠时代的对齐补丁），
    // 现在是控制行左侧的一个紧凑整体，与控制键/音量同高。
    h += ".nptime{font-size:12px;color:var(--mut2);display:flex;align-items:center;gap:6px;font-variant-numeric:tabular-nums;white-space:nowrap}";
    h += ".nptime .tval{font-weight:600;color:var(--txt2);min-width:0}";
    h += ".nptime .tsep{opacity:.45}";
    h += ".npseek{width:100%;height:5px;border-radius:3px;background:rgba(255,255,255,.16);position:relative;cursor:pointer;transition:height .15s;touch-action:none;-webkit-user-select:none;user-select:none}";
    h += ".npseek:hover{height:7px}";
    h += ".npseek>i{position:absolute;left:0;top:0;bottom:0;border-radius:2px;background:var(--acc);width:0}";
    h += ".nptime .tlab{font-size:10px;color:var(--mut2);letter-spacing:.4px}";
    h += ".nptime .tval{min-width:42px;text-align:center;font-weight:600;color:var(--txt2)}";
    h += ".nptime .tsep{opacity:.45;margin:0 1px;text-align:center;min-width:10px}";
    // 整页音量（用户 UI2：单曲播放页缺音量调节；261024-01 #3b ①：并入控制行，不再单独占底部一行）
    h += ".npvol{display:flex;align-items:center;gap:8px;color:var(--mut);width:auto;min-width:150px}";
    h += ".npvol input[type=range]{width:104px;accent-color:var(--acc)}";
    h += ".npvol .vlab{font-size:11px;min-width:58px;white-space:nowrap;text-align:right;font-variant-numeric:tabular-nums;color:var(--txt2)}";
    // 行3：歌词区（独立滚动，min-height:0 保证网格行真的能压缩 —— 这是 1024x640 下
    // 歌词压到进度条上的根因：旧实现 .nplyric 固定 58vh 且控件绝对定位，二者必然重叠）
    h += ".nplyric2{--nppad:0px;min-height:0;overflow-y:auto;overflow-x:hidden;text-align:center;scrollbar-width:none;padding:2px 0;-webkit-mask-image:linear-gradient(180deg,transparent 0,#000 26px,#000 calc(100% - 26px),transparent 100%);mask-image:linear-gradient(180deg,transparent 0,#000 26px,#000 calc(100% - 26px),transparent 100%)}";
    // 无歌词/纯音乐时把提示垂直居中，避免大片空白显得像没加载出来
    h += ".nplyric2.empty{display:flex;flex-direction:column;align-items:center;justify-content:center}";
    h += ".nplyric2::-webkit-scrollbar{display:none}";
    // 261024-02 #4：上下留半屏空白，让**第一行和最后一行也能滚到容器正中**
    //（否则首行贴顶、末行贴底，"active 行居中"在两端的数学目标不可达）
    // 261024-03 #3：上下留白改由 JS 按【真实行高】写进 --nppad（= (容器高 - 行高)/2）。
    // 旧实现写死 calc(50% - 22px)，22px 只是某个字号下的一半行高：893x587 档行高 27px 时
    // 少留 8.7px ⟹ 首行/末行永远差 8.7/9.4px 才到正中（实测数字见 tools/lyr_dpr.js 输出）。
    h += ".nplyric2::before,.nplyric2::after{content:'';display:block;height:var(--nppad,0px);pointer-events:none}";
    // 纯文本歌词（无时间轴）的显式提示：旧版只是"不滚动"，用户看起来像坏了
    h += ".ly-hint{position:sticky;top:0;z-index:2;font-size:10.5px;letter-spacing:.3px;color:var(--mut2);background:var(--bg);border-bottom:1px solid var(--line);padding:3px 0;margin-bottom:4px;pointer-events:none}";
    h += ".npline{font-size:clamp(13px,1.9vh,17px);line-height:2.05;color:var(--mut);transition:.18s}";
    h += ".npline.on{color:var(--txt);font-weight:650;transform:scale(1.03)}";
    // 行2 左竖栏（1.1.4-beta4）：音频分析 #npAnal。三级折叠（L0 摘要 / L1 指标 / L2 全部原始值）。
    // 与旧「通栏行」的区别：现在是 .npbody 的左竖栏，**铺满行2 高度**（不再有 38vh 限高），
    //   卡片区单列纵向排列、头部固定、卡片区自己滚 ⟹ 不抢中间歌词、也不把控制区顶出屏幕。
    // 设计约束（沿用）：紧凑低调、只用既有 CSS 变量 ⟹ 深/浅/蓝三套主题自动跟随。
    h += "#npAnal{position:relative;min-height:0;display:flex;flex-direction:column;gap:6px;padding:8px 11px 9px;border-radius:14px;"
         "background:rgba(255,255,255,.045);border:1px solid rgba(255,255,255,.08);backdrop-filter:blur(8px);"
         "overflow:hidden}";
    // 1.1.4-beta6（审计 L8）：栏头「收起」键改绝对定位在面板右上角，避免在窄栏里被 flex-wrap
    // 挤到第二行、变成一个孤立的 ‹ 按钮。
    // 1.1.4-beta10 第 2 轮（用户对照截图）：「左面的这个按钮排布没有右面的和谐」。
    //   右栏（AI 整理）之所以和谐：**一行小标题 + 右边缘一枚淡圆形图标键**，没有多余边框；
    //   而左栏当时是 标题 + 状态 + 三枚各自带描边的小药丸 + 一枚带描边的收起键 ——
    //   300px 的窄头里堆了 5 个有边框的东西，视觉上全是「按钮」，自然不和谐。
    //   现在改成与右栏**同一套语言**：
    //     ① 标题用右栏 .nprailcap 同款字号字距（9.5px / 1.5px），不与正文抢层级；
    //     ② 收起键换成与 .nprailhide 完全相同的 22px 圆形图标键（无边框，悬停才出色块）；
    //     ③ 三个动作合并成**一个分段控件**，左分析头与右 AI 栏头共用同一套 .npseg 规则
    //        （一个外框 + 内部发丝分隔），从「三枚药丸」变成「一个控件里的三段」，边框数量 3 → 1；
    //     ④ 状态文字移到标题行右端（收起键左侧），比按钮更弱一档。
    //   判据见 tools/check_b10_ui.js 的 C6（外框恰 1 个、三段落同框、收起键与右栏同尺寸同圆角）。
    h += ".anlhead{display:flex;flex-direction:column;align-items:stretch;gap:8px;flex:none;min-width:0}";
    h += ".anlheadtop{display:flex;align-items:center;gap:8px;min-width:0;padding-right:26px}";
    h += ".anlacts{display:flex;align-items:center;justify-content:flex-end;min-width:0}";
    h += ".npseg{display:inline-flex;align-items:stretch;border:1px solid var(--line);border-radius:9px;"
         "overflow:hidden;background:var(--hov);max-width:100%;min-width:0;flex:none}";
    h += ".npseg>b{font-size:10.5px;font-weight:600;padding:3px 11px;color:var(--txt2);cursor:pointer;"
         "white-space:nowrap;transition:.13s;display:inline-flex;align-items:center;gap:5px;"
         "border-left:1px solid var(--line);min-width:0}";
    h += ".npseg>b:first-child{border-left:0}";
    h += ".npseg>b:hover{background:var(--hov2);color:var(--txt)}";
    h += ".npseg>b.on{color:var(--ok-text);background:var(--ok-bg)}";
    h += ".npseg>b.pri{color:var(--acc-text)}";
    h += ".npseg>b.pri:hover{background:var(--acc-weak);color:var(--acc)}";
    h += "html[data-theme=light] .npseg,html[data-theme=blue] .npseg{border-color:rgba(15,23,42,.14);background:rgba(15,23,42,.03)}";
    h += "html[data-theme=light] .npseg>b,html[data-theme=blue] .npseg>b{border-left-color:rgba(15,23,42,.12)}";
    // 收起键：与右栏 .nprailhide 同一枚圆形图标键（同尺寸、同圆角、同悬停反馈）
    h += ".anlhide{position:absolute;top:7px;right:8px;width:22px;height:22px;border-radius:50%;display:grid;"
         "place-items:center;color:var(--mut2);padding:0;transition:.13s;flex:none;background:transparent;border:0;cursor:pointer}";
    h += ".anlhide:hover{background:var(--hov2);color:var(--txt)}";
    h += ".anllab{font-size:9.5px;letter-spacing:1.5px;color:var(--mut2);font-weight:700;flex:none;padding:0 2px}";
    h += "#npAnlStat{font-size:10px;color:var(--mut2);flex:1 1 auto;min-width:0;overflow:hidden;text-overflow:ellipsis;"
         "white-space:nowrap;font-variant-numeric:tabular-nums;text-align:right;padding-right:2px}";
    // 自动开启态：段内一枚 5px 实心点（与右栏卡片状态点同一套视觉）
    h += ".npseg>b.auto.on::before{content:'';display:inline-block;width:5px;height:5px;border-radius:50%;"
         "background:currentColor;flex:none}";
    // 卡片区：左竖栏窄 ⟹ 单列纵向堆叠（旧通栏用 auto-fit 多列），头部固定、卡片区自己滚。
    // 1.1.5-beta1（用户 2026-11-09 反馈「音质分析栏目三挡显示，中间档的右侧卡片圆角
    //   部分被滚动条挡住了，需要同步这三档的卡片尺寸」）：
    //   ① 卡片变高的档（L1 详细 / L2 全部指标）才会溢出出滚动条；macOS 的 WKWebView 用
    //      **覆盖式**滚动条，滚动时它画在内容上面 ⟹ 卡片右侧 10px 圆角被压住；
    //      Chromium 的自绘滚动条（::-webkit-scrollbar）则占 6px 布局宽度；
    //   ② 于是「摘要档无滚动条 / 详细档有」还会让卡片宽度跟着跳。
    //   修法：滚动区**恒定**预留一条 13px 的滚动条沟槽 —— overflow-y:scroll 让滚动条从
    //   L0 起就存在（三档卡片同宽），负外边距把这条沟槽放进 #npAnal 自己的右内边距里，
    //   卡片右缘因此仍与左缘对称（≈12px），滚动条只画在沟槽上、永远不压圆角。
    //   判据见页面内自检 C8（width(L0)==width(L1)==width(L2) 且卡片右缘距滚动条 ≥8px）。
    h += "#npAnlBody{min-height:0;overflow-y:scroll;display:grid;grid-template-columns:minmax(0,1fr);"
         "gap:8px;align-content:start;padding-right:13px;margin-right:-11px;scrollbar-width:thin}";
    h += "#npAnlBody::-webkit-scrollbar{width:6px}";
    h += "#npAnlBody::-webkit-scrollbar-thumb{background:var(--line);border-radius:3px}";
    h += ".anlcard{min-width:0;border-radius:10px;border:1px solid var(--line);background:var(--bg2);"
         "padding:7px 9px 8px;display:flex;flex-direction:column;gap:4px}";
    h += ".anlchd{display:flex;align-items:center;gap:6px;min-width:0;cursor:pointer}";
    h += ".anlchd:hover .anlct{color:var(--txt)}";
    h += ".anlct{font-size:10.5px;font-weight:700;letter-spacing:.8px;color:var(--mut2);flex:none;transition:.13s}";
    h += ".anlbadge{font-size:9.5px;padding:1px 5px;border-radius:5px;background:var(--acc-weak);color:var(--acc-text);"
         "border:1px solid var(--acc-weak);font-weight:600;flex:none;white-space:nowrap}";
    h += ".anlcs{font-size:11.5px;line-height:1.45;color:var(--txt);min-width:0}";
    // 指标网格：2 列（Lead 明确要求 2 列），标签左、值右；值等宽数字，便于纵向比对
    h += ".anlgrid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:1px 10px;min-width:0}";
    h += ".anlml{display:flex;align-items:baseline;justify-content:space-between;gap:8px;min-width:0;padding:1px 0;"
         "border-bottom:1px solid rgba(255,255,255,.045)}";
    h += ".anlml.wide{grid-column:1/-1}";
    h += ".anllb{font-size:10px;color:var(--mut2);white-space:nowrap}";
    h += ".anlv{font-size:11px;color:var(--txt);font-variant-numeric:tabular-nums;white-space:nowrap;overflow:hidden;"
         "text-overflow:ellipsis;text-align:right}";
    // N/A 的文案（"不适用（采样率 ≤20 kHz）"这类）比数字长得多：允许换行，绝不用省略号把原因吃掉
    h += ".anlv.na{color:var(--mut2);font-size:10.5px;white-space:normal;line-height:1.35}";
    h += ".anlv.warn{color:var(--warn);font-weight:600}";
    h += ".anlsec{grid-column:1/-1;font-size:10px;font-weight:700;letter-spacing:.7px;color:var(--acc-text);"
         "margin-top:3px;padding-top:3px;border-top:1px solid var(--line)}";
    // 真峰过载警告：这是「母带要修」的强信号，任何层级都不许被折叠掉
    h += ".anlwarn{font-size:10.5px;line-height:1.5;color:var(--warn);background:rgba(234,179,8,.10);"
         "border:1px solid rgba(234,179,8,.24);border-radius:7px;padding:3px 7px}";
    h += ".anlgrid .anlwarn{grid-column:1/-1}";
    h += ".anlwarn .anlwh{color:var(--mut2);font-size:9.5px}";
    h += ".anlnote{grid-column:1/-1;font-size:10px;line-height:1.45;color:var(--mut2);word-break:break-word}";
    // 浅色/浅蓝主题：浮卡的半透明白底在浅背景上等于没有 ⟹ 换成低对比深色描边（与 .nprailcard 同一套做法）
    h += "html[data-theme=light] #npAnal,html[data-theme=blue] #npAnal{background:rgba(15,23,42,.04);border-color:rgba(15,23,42,.10)}";
    h += "html[data-theme=light] .anlcard,html[data-theme=blue] .anlcard{background:rgba(255,255,255,.78);"
         "border-color:rgba(15,23,42,.14);box-shadow:0 1px 2px rgba(15,23,42,.05)}";
    h += "html[data-theme=light] .anlml,html[data-theme=blue] .anlml{border-bottom-color:rgba(15,23,42,.08)}";
    h += "html[data-theme=light] .anlwarn,html[data-theme=blue] .anlwarn{background:rgba(180,83,9,.09);border-color:rgba(180,83,9,.24)}";
    // 矮窗（1024x640 这类）：竖栏铺满行2（不再限高），只压缩内边距与字号；
    //   行2 高度由 .npgrid 的 minmax(0,1fr) 统一约束，控制区永远留在屏幕内。
    h += "@media (max-height:720px){#npAnal{padding:6px 9px 7px;gap:4px}"
         "#npAnlBody{gap:6px}.anlcs{font-size:11px}}";
    // 窄窗：竖栏内指标网格改单列（标签+值一行），避免数值被截成"14.60…"
    h += "@media (max-width:1100px){.anlgrid{grid-template-columns:minmax(0,1fr)}}";
    // 行4：控制区（261024-01 #3b ①：音量不再是底部独立一行）——
    //   进度条一行；下面**同一行**放「时间（左）/ 控制键（中）/ 音量（右）」，
    //   三列都居中于同一条竖轴，整页底部只剩这一块控制区。
    h += ".npctl2{min-height:0;display:grid;grid-template-rows:auto auto;gap:12px;justify-items:center}";
    h += ".npctlrow{display:grid;grid-template-columns:minmax(0,1fr) auto minmax(0,1fr);align-items:center;gap:16px;width:100%}";
    h += ".npctlrow .nptime{justify-self:start}";
    h += ".npctlrow .npkeys{justify-self:center}";
    h += ".npctlrow .npvol{justify-self:end}";
    h += ".npdstat{font-size:10.5px;color:var(--mut2);white-space:nowrap;flex:none}";
    h += ".npdbody{flex:1;min-height:0;overflow:auto;padding:14px 16px 22px;font-size:12.5px;line-height:1.7;color:var(--txt2);scrollbar-width:thin}";
    h += ".npdbody::-webkit-scrollbar{width:6px}";
    h += ".npdbody::-webkit-scrollbar-thumb{background:var(--line);border-radius:3px}";
    h += ".npdsec{margin-bottom:8px}";
    h += ".npdsec h4{font-size:12px;color:var(--txt);margin:0 0 4px;font-weight:650}";
    h += ".npdbody p{margin:0 0 5px}";
    // 标签值网格（261024-01 #4）：label 小字灰、value 主色；长文本（简介/曲目列表/制作人员…）独占整行。
    // 三处复用：单曲页抽屉 / 专辑页简介 / 艺术家页资料 —— 一致性靠同一份样式。
    h += ".efields{display:grid;grid-template-columns:repeat(auto-fill,minmax(178px,1fr));gap:13px 22px}";
    h += ".efrow{min-width:0}";
    h += ".efrow.wide{grid-column:1/-1}";
    h += ".efrow .lb{font-size:10px;letter-spacing:.8px;color:var(--mut2);font-weight:600;margin-bottom:3px}";
    h += ".efrow .vl{font-size:12.5px;line-height:1.72;color:var(--txt);word-break:break-word}";
    h += ".efrow.wide .vl{color:var(--txt2);white-space:pre-wrap}";
    h += ".efrow .vl a{color:var(--acc-text)}";
    // 261024-02 #3：本地曲目列表（序号 / 曲名 / 时长 三列，等宽数字保证时长右对齐）
    h += ".ef-tracklist{display:flex;flex-direction:column;gap:1px;margin-top:2px}";
    h += ".eft-row{display:grid;grid-template-columns:26px minmax(0,1fr) auto;gap:10px;align-items:baseline;padding:3px 0;border-bottom:1px solid rgba(255,255,255,.05)}";
    h += ".eft-row:last-child{border-bottom:0}";
    h += ".eft-n{font-family:ui-monospace,Consolas,monospace;font-size:11px;color:var(--mut2);text-align:right}";
    h += ".eft-t{color:var(--txt);overflow:hidden;text-overflow:ellipsis;white-space:nowrap}";
    h += ".eft-d{font-family:ui-monospace,Consolas,monospace;font-size:11.5px;color:var(--mut);font-variant-numeric:tabular-nums}";
    h += ".trlist-head{display:flex;align-items:baseline;gap:8px;padding:2px 4px 8px;border-bottom:1px solid var(--line);margin-bottom:4px}";
    h += ".trlist-head .lb{font-size:11px;letter-spacing:1px;color:var(--mut2);font-weight:700}";
    h += ".trlist-head .sp{flex:1}";
    h += ".trlist-head .sum{font-size:11.5px;color:var(--mut);font-variant-numeric:tabular-nums}";
    // 261024-02 #2：资料里可点的外链（点击交给宿主用系统浏览器打开）
    h += ".eflink{color:var(--acc-text);text-decoration:none;border-bottom:1px dashed currentColor;cursor:pointer;word-break:break-all}";
    h += ".eflink:hover{color:var(--acc)}";
    h += "html[data-theme=light] .eft-row,html[data-theme=blue] .eft-row{border-bottom-color:var(--line)}";
    h += ".npdskel i{display:block;height:9px;border-radius:5px;margin-bottom:8px;background:linear-gradient(90deg,var(--hov),var(--hov2) 45%,var(--hov));background-size:220% 100%;animation:npskel 1.4s ease-in-out infinite}";
    h += "@keyframes npskel{0%{background-position:0 0}100%{background-position:-220% 0}}";
    h += "@media (prefers-reduced-motion:reduce){.npdskel i{animation:none}}";
    h += ".npdhint{font-size:11px;color:var(--mut2);line-height:1.6}";
    h += ".npdwork{display:flex;align-items:center;gap:10px;padding:5px 0;border-bottom:1px solid rgba(255,255,255,.07);font-size:11.5px;color:var(--txt2)}";
    h += ".npdwork .wy{font-family:ui-monospace,Consolas,monospace;color:var(--mut);width:38px;flex:none}";
    h += ".npdwork .wt{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}";
    h += ".npdwork .wp{color:var(--mut2);flex:none;max-width:34%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}";
    // 2026-10-25（用户报「就是这个按钮的问题」）：返回按钮原来用 rgba(255,255,255,.12)
    // 半透明底 + 无边框，而单曲页是全屏**浅色渐变**覆盖层 ⟹ 按钮几乎看不见（截图里只剩
    // 一个淡淡的箭头，被误认为压在红绿灯上）。同时 machost 的 top:46px 紧贴红绿灯下沿。
    // 修法：改成**实底 + 描边 + 阴影**，浅/深主题各自有明确对比；machost 下再下移，
    // 与红绿灯留出清晰间隙。位置仍贴左上（返回语义一致），不改成别的位置。
    // 2026-10-25（用户第三轮反馈）：原来放左上角、还要靠 padding 给它让位，
    // 结果孤零零飘在封面左边。用户要求「右上角放一个缩小图标，圆形里带俩箭头」——
    // 也就是 macOS 全屏窗口那个「退出全屏/缩小」的视觉语义，放右上角不占内容区。
    h += ".npclose{position:absolute;top:16px;right:18px;width:38px;height:38px;border-radius:50%;";
    h += "background:rgba(255,255,255,.92);border:1px solid rgba(15,23,42,.14);";
    h += "box-shadow:0 1px 3px rgba(15,23,42,.16);";
    h += "display:flex;align-items:center;justify-content:center;color:var(--txt);z-index:6;";
    h += "transition:background .15s,transform .12s}";
    h += ".npclose:hover{background:#fff;transform:scale(1.04)}";
    h += ".npclose:active{transform:scale(.97)}";
    // 深色主题下改用深底，避免白色圆盘在暗背景上刺眼
    h += "html[data-theme=dark] .npclose{background:rgba(30,32,38,.92);border-color:rgba(255,255,255,.16);";
    h += "box-shadow:0 1px 3px rgba(0,0,0,.4)}";
    h += "html[data-theme=dark] .npclose:hover{background:rgba(48,50,58,.96)}";
    // 1.1.4-beta6：单曲页右上角「侧栏开关」组（左分析 / 右 AI 资料）。
    // 和返回按钮同一枚圆盘视觉，紧挨在它左侧；aria-pressed 表示面板当前是否显示，
    // 关闭态图标上画一道斜杠（一眼看出「现在不显示」）。面板头部也各有隐藏键，两处同源。
    h += ".nppanels{position:absolute;top:16px;right:66px;z-index:6;display:flex;align-items:center;gap:8px}";
    h += ".nptoggle{position:relative;width:34px;height:34px;border-radius:50%;display:flex;align-items:center;justify-content:center;";
    h += "background:rgba(255,255,255,.92);border:1px solid rgba(15,23,42,.14);box-shadow:0 1px 3px rgba(15,23,42,.16);";
    h += "color:var(--txt2);transition:background .15s,transform .12s,color .15s,border-color .15s}";
    h += ".nptoggle:hover{background:#fff;color:var(--txt);transform:scale(1.04)}";
    h += ".nptoggle:active{transform:scale(.97)}";
    h += ".nptoggle.on{color:var(--acc-text);border-color:var(--acc-weak)}";
    h += ".nptoggle[aria-pressed=false]::after{content:'';position:absolute;left:7px;right:7px;top:50%;height:1.5px;";
    h += "border-radius:1px;background:currentColor;opacity:.62;transform:rotate(-42deg)}";
    h += "html[data-theme=dark] .nptoggle{background:rgba(30,32,38,.92);border-color:rgba(255,255,255,.16);box-shadow:0 1px 3px rgba(0,0,0,.4)}";
    h += "html[data-theme=dark] .nptoggle:hover{background:rgba(48,50,58,.96)}";
    h += "@media (max-width:1120px){.nppanels{right:62px;gap:6px}.nptoggle{width:32px;height:32px}}";

    // machost：红绿灯占顶部约 8..30px，这里从 46 下移到 52，留出明确间隙
    // 2026-10-25（用户第二次反馈「按钮还在这」）：上一版把 top 从 46 挪到 52 没用 ——
    // 因为 .npgrid 的 padding-top 是 44px，封面从 y=44 开始，而按钮占 52..90
    // ⟹ 仍然压住封面 46px（截图红框正是这个）。
    //
    // 正确做法：machost 下把「按钮」和「内容」一起下移，让按钮待在红绿灯右侧的空白带里，
    // 且内容（封面）从按钮下方开始，两者不再重叠：
    //   · 红绿灯占 y≈8..30，按钮放在 y=34（36px 高 → 占 34..70）
    //   · npgrid 的 padding-top 抬到 78px（按钮底部 70 + 8px 间隙）⟹ 封面从 78 开始
    // 非 machost（浏览器直开）没有红绿灯，保持原来的 16px 不变。
    // 按钮已移到右上角，那里没有红绿灯 ⟹ 不需要纵向让位，也不需要再给内容加 padding-top
    // （之前为左上按钮加的 78px 会让封面整体下移，视觉上很空，现在恢复原布局）。
    h += "html.machost .npclose{top:16px;right:20px}";
    h += "html.machost .nppanels{right:68px}";
    // 窄/矮窗口（用户 261023-04 #6 的 1024x640）：压缩行高与留白，但行间距不小于 12px
    h += "@media (max-height:720px){.npgrid{padding:36px var(--npgut) 10px;gap:12px}.nphero{gap:16px}.npcover{height:clamp(108px,22vh,164px)}.npkind{margin-bottom:5px}.nptit{font-size:19px}.npsub{font-size:11.5px;margin-top:5px}.npmline{margin-top:6px;min-height:20px}.npctl2{gap:8px}.npdbody{font-size:12px;line-height:1.6}}";
    h += "@media (max-width:1120px){.npgrid{padding:38px var(--npgut) 12px}.nphero{gap:16px}.npcover{height:clamp(108px,20vh,180px)}}";
    // 浅色/浅蓝主题：整页跟随主题，Windows 原生标题栏（已按同一主题上色）才不会
    // 出现"上面一条浅色、下面一整块深色"的割裂感。
    h += "html[data-theme=light] .npbg,html[data-theme=blue] .npbg{filter:blur(64px) saturate(1.05) brightness(1.12)}";
    h += "html[data-theme=light] .npveil{background:linear-gradient(180deg,rgba(244,246,249,.62),rgba(244,246,249,.95))}";
    h += "html[data-theme=blue] .npveil{background:linear-gradient(180deg,rgba(233,242,255,.64),rgba(233,242,255,.96))}";
    // 2026-10-25：原来这两行会把浅色/蓝色主题的 .npclose 又改回 rgba(15,23,42,.08) 半透明
    // （等于把上面刚修好的实底样式覆盖掉，按钮重新变得几乎看不见）。
    // 浅色主题本来就该用上面那套白底+描边，所以这里只保留一个略深的 hover，不再改底色。
    h += "html[data-theme=light] .npclose:hover,html[data-theme=blue] .npclose:hover{background:rgba(15,23,42,.06)}";
    h += "html[data-theme=light] .npseek,html[data-theme=blue] .npseek{background:rgba(15,23,42,.16)}";
    h += "html[data-theme=light] .npcover img,html[data-theme=blue] .npcover img{box-shadow:0 24px 70px rgba(15,23,42,.22)}";
    h += "html[data-theme=light] .nprailcard,html[data-theme=blue] .nprailcard{background:rgba(15,23,42,.04);border-color:rgba(15,23,42,.10)}";
    h += "html[data-theme=light] .npdwork,html[data-theme=blue] .npdwork{border-bottom-color:var(--line)}";
    h += ".k{width:32px;height:32px;border-radius:9px;display:grid;place-items:center;color:var(--mut);transition:.13s}";
    h += ".k:hover{background:var(--hov2);color:var(--txt)}";
    // Apple Music 的主播放键是 34px 珊瑚红实心圆
    h += ".k.big{width:34px;height:34px;border-radius:50%;background:var(--acc);color:#fff;box-shadow:0 2px 10px var(--acc-weak)}";
    h += ".k.big:hover{filter:brightness(1.08)}";
    // 2026-10-25（排版协调）：进度条一行与上面的控制键行**共用同一条中轴**，时间标签定宽
    // （等宽数字 + 固定 min-width）⟹ 进度条两端与时间基线稳定，不会随 "0:07"→"1:02:33" 抖动。
    h += ".prog{width:100%;display:flex;align-items:center;gap:8px;font-size:10.5px;color:var(--mut2);font-variant-numeric:tabular-nums;max-width:560px;min-width:0}";
    h += ".prog>#tpos,.prog>#tdur{flex:none;min-width:34px;line-height:1.4}";
    h += ".prog>#tpos{text-align:right}.prog>#tdur{text-align:left}";
    h += ".track{flex:1 1 auto;height:5px;border-radius:3px;background:var(--track);overflow:hidden;cursor:pointer;position:relative;min-width:0;touch-action:none;-webkit-user-select:none;user-select:none}";
    // 1.1.0（拖动不丝滑）：填充条**不能**带 width 过渡 —— 0.18 s 的补间会让它永远慢光标
    //   半拍（拖动时看起来像"黏"）。平滑推进改由 requestAnimationFrame 每帧直接写 width 完成。
    h += ".track i{display:block;height:100%;border-radius:3px;background:linear-gradient(90deg,var(--acc),var(--acc2));transition:none;width:0}";
    h += ".vol{display:flex;align-items:center;gap:8px;justify-content:flex-end;justify-self:end;min-width:0}.vol input[type=range]{width:88px;accent-color:var(--acc)}";
    h += ".badge{font-size:9.5px;padding:2px 7px;border-radius:5px;background:var(--acc-weak);color:var(--acc-text);border:1px solid var(--acc-weak);font-weight:600;letter-spacing:.3px;white-space:nowrap}";
    h += ".badge.g{background:var(--ok-bg);color:var(--ok-text);border-color:var(--ok-line)}";
    h += ".chip{display:inline-flex;align-items:center;gap:5px;font-size:11px;padding:3px 9px;border-radius:12px;background:var(--bg3);color:var(--txt2);border:1px solid var(--line);cursor:pointer;transition:.15s;user-select:none}";
    h += ".chip:hover{background:var(--hov);color:var(--txt);border-color:var(--acc)}";
    h += ".toast{position:fixed;left:50%;transform:translateX(-50%);bottom:104px;z-index:21;background:var(--toast);border:1px solid var(--line);border-radius:9px;padding:9px 17px;font-size:12px;opacity:0;transition:.25s;pointer-events:none;box-shadow:0 8px 26px var(--shadow)}";
    h += ".toast.on{opacity:1;bottom:114px}";
    h += ".scanbar{height:3px;background:var(--acc-weak);border-radius:2px;overflow:hidden;margin:8px 18px 0}";
    h += ".scanbar i{display:block;height:100%;background:linear-gradient(90deg,var(--acc),var(--acc2));width:0;transition:width .3s}";
    // 右栏标签页
    h += ".rtab{padding:4px 10px;border-radius:7px;font-size:11.5px;color:var(--mut);transition:.13s}";
    h += ".rtab:hover{background:var(--hov);color:var(--txt)}";
    h += ".rtab.on{background:var(--acc-weak);color:var(--acc-text);font-weight:600}";
    // 歌词
    h += "#lyricbox{--lyrpad:0px;height:100%;overflow:auto;padding:18px 20px;text-align:center;position:relative}";
    // 同上：留白按真实行高算（旧 calc(50% - 18px) 在行高 34px 时也差 1px，行高变化后误差更大）
    h += "#lyricbox::before,#lyricbox::after{content:'';display:block;height:var(--lyrpad,0px)}";
    h += ".ly{font-size:13.5px;line-height:2.1;color:var(--mut2);transition:.2s;cursor:pointer;border-radius:6px;padding:1px 6px}";
    h += ".ly:hover{background:var(--hov);color:var(--mut)}";
    h += ".ly.on{color:var(--txt);font-weight:600;font-size:15px}";
    h += ".ly.none{color:var(--mut2);font-size:12px;line-height:1.9}";
    // 播放列表
    h += ".plrow{display:flex;align-items:center;gap:8px;padding:8px 14px;cursor:pointer;font-size:12.5px;border-bottom:1px solid var(--line)}";
    h += ".plrow:hover{background:var(--hov)}";
    h += ".plrow .nm{flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}";
    h += ".plrow .n{font-size:11px;color:var(--mut2)}";
    h += ".plrow button{color:var(--mut2);font-size:14px;padding:0 5px}";
    h += ".plrow button:hover{color:var(--danger)}";
    // 我的最爱
    h += ".favhint{padding:8px 16px;font-size:12px;color:var(--txt2);background:var(--hov);border-radius:8px;margin-bottom:12px}";
    h += ".favhead{display:grid;gap:8px;padding:6px 12px;font-size:11px;color:var(--mut2);border-bottom:1px solid var(--line);align-items:center}";
    h += ".favrow{cursor:pointer}";
    h += ".favrow.fsel{background:var(--hov);border-color:var(--acc-weak)}";
    // 我的歌单（保存的队列）
    h += ".sqlist{margin-top:4px;display:flex;flex-direction:column;gap:2px}";
    // 2026-10-28 用户实测（截图圈出）：歌单区块与侧栏其它分组「不和谐」——
    //   ① 标题用的是 6px/14px 的自定义内边距，而同侧栏分组标题 .sec 是 14px/11px、导航项 .nav 是 8px/11px，
    //      三条竖线各错一点，视觉上就"歪"了；
    //   ② 空状态那句「点击右上角「＋ 新建」创建歌单」既冗余（按钮就在同一行）又多余占一行；
    //   ③ 行高比 .nav 矮（6px vs 8px），混排时节奏被打断。
    // 现在：标题与 .sec 同基线、行项与 .nav 同内边距，空状态改成**可点的整行占位**（去掉那句提示）。
    h += ".sqhd{display:flex;align-items:center;justify-content:space-between;margin:14px 11px 5px;font-size:11px;font-weight:600;color:var(--mut);letter-spacing:.5px}";
    h += ".sqhd .sqnew-btn{font-size:11.5px;font-weight:500;color:var(--mut);background:none;border:0;padding:2px 6px;border-radius:6px;cursor:pointer;line-height:1.3}";
    h += ".sqhd .sqnew-btn:hover{color:var(--txt);background:var(--hov)}";
    // 边框盒子必须与 .nav 的盒子同左沿（12px），否则虚线框比导航行窄一格、"像从半截开始"；
    // 内部 padding 仍用 11px，保证文字与导航行文字同基线（都从 23px 起）。
    h += ".sqempty{display:flex;align-items:center;gap:6px;margin:2px 0 4px;padding:8px 11px;font-size:13px;color:var(--mut);border:1px dashed var(--line);border-radius:8px;cursor:pointer;transition:background .12s,color .12s}";
    h += ".sqempty:hover{color:var(--txt);background:var(--hov);border-color:var(--line2,var(--line))}";
    h += ".sqrow{display:flex;align-items:center;justify-content:space-between;padding:8px 11px;font-size:13px;border-radius:8px;cursor:pointer}";
    h += ".sqrow:hover{background:var(--hov)}";
    h += ".sqrow.on{background:var(--acc-weak);color:var(--acc-text);font-weight:600}";
    h += ".sqrow .sqn{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}";
    h += ".sqb{width:18px;height:18px;display:inline-flex;align-items:center;justify-content:center;font-size:12px;color:var(--mut);border-radius:4px;cursor:pointer;margin-left:4px}";
    h += ".sqb:hover{color:var(--txt);background:var(--hov)}";
    h += ".sqb.del:hover{color:var(--err)}";
    // 队列排序条与队列增强
    h += ".qsortbar{display:flex;justify-content:flex-end;align-items:center;padding:10px 20px 4px;gap:8px}";
    h += ".qlist2{padding:4px 0 24px}";
    // 弹层与信号链（2026-10-25 Apple Music / Roon 高保真信号链重构）
    //   根因修复：之前 .cnode .k 与播放控制键 .k（width:32px;height:32px;display:grid）撞类名，
    //   导致信号链每个小标题都被撑成 32x32 的方块！且顶部 BIT-PERFECT 横幅也被画了红色圆点。
    h += "#modal{position:fixed;inset:0;z-index:120;background:rgba(0,0,0,.42);backdrop-filter:blur(8px);-webkit-backdrop-filter:blur(8px);display:none;place-items:center;padding:16px;box-sizing:border-box;overflow:auto}";
    // 2026-10-28（用户实测）：z-index 原为 40，低于 #npPage(70) ⟹ 单曲页里「推送到设备」
    // 的弹窗被整页压住看不见。弹窗必须盖住所有页面层（npPage 70 / 抽屉 6 / 底栏 15）。
    h += "#modal.on{display:grid}";
    h += ".mcard{width:min(560px,92vw);max-height:calc(100vh - 48px);display:flex;flex-direction:column;overflow:hidden;background:var(--bg2);border:1px solid var(--line2,var(--line));border-radius:18px;box-shadow:0 28px 80px rgba(0,0,0,.35)}";
    h += ".mhead{display:flex;align-items:center;gap:10px;padding:15px 20px;border-bottom:1px solid var(--line);font-size:15px;font-weight:700;letter-spacing:-.2px;flex:none;background:var(--bg2)}";
    h += ".mbody{padding:16px 20px 18px;flex:1;min-height:0;overflow:auto}";
    h += ".chain-hero{display:flex;align-items:center;gap:13px;padding:12px 15px;border-radius:12px;border:1px solid var(--ok-line);background:var(--ok-bg);margin-bottom:12px}";
    h += ".chain-hero.direct{border-color:rgba(191,90,242,.35);background:rgba(191,90,242,.11)}";
    h += ".chain-hero.warn{border-color:rgba(245,158,11,.35);background:rgba(245,158,11,.10)}";
    h += ".chain-hero .ch-ic{width:32px;height:32px;border-radius:50%;display:grid;place-items:center;font-size:14px;font-weight:800;color:#fff;background:var(--ok);flex:none;box-shadow:0 3px 10px var(--ok-line)}";
    h += ".chain-hero.direct .ch-ic{background:var(--bp-direct);box-shadow:0 3px 10px rgba(191,90,242,.35)}";
    h += ".chain-hero.warn .ch-ic{background:var(--warn);box-shadow:0 3px 10px rgba(245,158,11,.35)}";
    h += ".chain-hero .ch-tx{min-width:0;flex:1}";
    h += ".chain-hero .ch-tt{font-size:13px;font-weight:750;letter-spacing:.3px;color:var(--ok-text);line-height:1.25}";
    h += ".chain-hero.direct .ch-tt{color:var(--bp-direct)}";
    h += ".chain-hero.warn .ch-tt{color:var(--warn)}";
    h += ".chain-hero .ch-sub{font-size:11.5px;color:var(--txt2);margin-top:2px;line-height:1.4}";
    h += ".chain{display:flex;flex-direction:column;gap:0;background:var(--bg);border:1px solid var(--line);border-radius:13px;padding:6px 14px}";
    h += ".cnode{display:flex;gap:12px;align-items:flex-start;padding:8px 0;position:relative}";
    h += ".cnode .dot{width:9px;height:9px;border-radius:50%;background:var(--ok);margin-top:5px;flex:none;box-shadow:0 0 0 3px var(--ok-bg);position:relative;z-index:2}";
    h += ".cnode.dsp .dot{background:#3b82f6;box-shadow:0 0 0 3px rgba(59,130,246,.16)}";
    h += ".cnode.gpu .dot{background:var(--ok);box-shadow:0 0 0 3px var(--ok-bg),0 0 10px var(--ok)}";
    h += ".cnode.tel .dot{background:var(--mut2);box-shadow:0 0 0 3px var(--hov)}";
    h += ".cnode .k{width:auto;height:auto;border-radius:0;display:flex;align-items:center;justify-content:space-between;gap:8px;place-items:unset;font-size:11px;letter-spacing:.3px;color:var(--mut);font-weight:650;white-space:nowrap;line-height:1.3}";
    h += ".cnode .cbadge{font-size:9.5px;font-weight:650;padding:1px 7px;border-radius:10px;background:var(--hov);color:var(--mut);letter-spacing:.2px}";
    h += ".cnode.lossless .cbadge{background:var(--ok-bg);color:var(--ok-text)}";
    h += ".cnode.gpu .cbadge{background:var(--ok-bg);color:var(--ok-text);border:1px solid var(--ok-line)}";
    h += ".cnode.dsp .cbadge{background:rgba(59,130,246,.12);color:#3b82f6}";
    h += ".cnode > div:last-child{min-width:0;flex:1}";
    h += ".cnode .v{font-size:12.5px;font-weight:500;color:var(--txt);margin-top:2px;line-height:1.4;word-break:break-word}";
    h += ".cline{width:1.5px;height:8px;background:var(--line2,var(--line));margin:-3px 0 -3px 3.75px}";
    h += ".chain-foot{margin-top:10px;font-size:11px;color:var(--mut);line-height:1.6;display:flex;align-items:center;justify-content:space-between;gap:8px}";
    // 设置页
    // 2026-10-26 B-2 保存栏（用户：「保存正常不应该在页面底部吗」）—— 第二轮，实测定位：
    //   第一轮把 #setpage 改成滚动容器（overflow:auto + flex:1 + min-height:0）**是对的**，
    //   headless Edge 实测：flexGrow=1 生效、scrollHeight>clientHeight 时 sticky 确实粘住。
    //   但 sticky 只解决"内容超过一屏"的情况；**内容不满一屏时它退化成普通块**，
    //   而 .setfoot 是最后一个子元素 ⟹ 停在内容末尾，而不是视口底部：
    //     实测 内容不足一屏的三页 —— meta 差距 284px、pcm 80px、sdm 62px（用户看到的"夹在中间"）。
    //   修法（不改 sticky，改成 flex 列 + margin-top:auto）：
    //     · #setpage.on 用 flex-direction:column；.setfoot{margin-top:auto}
    //       ⟹ 内容不满一屏时贴底；内容超过一屏时 margin-top:auto 不产生额外空间，自然跟随滚动。
    //     · 实测修复后：七个页签的"距视口底"全部 = 24px（即 padding-bottom），且滚到最底不被 .bar 遮挡。
    //   注意 display:block→flex 不能让 sticky 失效，所以同时保留 sticky 作为超长内容时的兜底。
    //
    // 2026-10-26 再改（用户两条要求，把上面那套 sticky 方案整体换掉）：
    //   ①「上边栏要贴合 UI」；②「设置里只有页面进行滚动」；③「保存/恢复默认做进各个页面里」。
    //   新结构：#setpage 只做布局容器（不滚），.stabs 固定一行，.sbody 独立滚动，
    //   保存栏由 JS 克隆进每个 .spane（见 ui_script.h 的 cloneFootIntoPanes()）。
    //   实测旧做法的两个病（本文件下方注释留档）：
    //     · .stabs 背景只覆盖内容宽度（250..1535 vs 容器 226..1568）⟹ 左右露底；
    //     · sticky 在 flex 列里未真正粘住（滚 60px 后 stabsTop 仍 80，容器顶 60）。
    //   新结构把 padding 从 #setpage 移到 .sbody/.stabs 各自承担 ⟹ 页签条能整行铺满，
    //   也不再有 sticky 的粘附范围问题。
    h += "#setpage{display:none;flex:1;min-height:0;flex-direction:column;overflow:hidden}";
    h += "#setpage.on{display:flex}";
    // .sbody = 唯一的滚动容器。padding 在这里给，左右 24px 与页签条对齐。
    h += ".sbody{flex:1;min-height:0;overflow-y:auto;overflow-x:hidden;padding:0 24px 24px}";
    h += ".sgroup{margin-bottom:22px;border:1px solid var(--line);border-radius:12px;background:var(--bg2);overflow:visible}";
    h += ".sghead{display:flex;align-items:center;gap:9px;padding:11px 16px;border-bottom:1px solid var(--line);font-weight:650;font-size:12.5px;background:var(--bg3);border-radius:11px 11px 0 0}";
    h += ".sghead .hint{font-weight:400;font-size:11px;color:var(--mut2)}";
    h += ".sgbody{padding:14px 16px;display:grid;grid-template-columns:repeat(auto-fill,minmax(260px,1fr));gap:14px 20px}";
    h += ".sfld{min-width:0}";
    h += ".sfld label{display:block;font-size:11px;color:var(--mut);margin-bottom:5px;font-weight:500}";
    h += ".sfld .hint{font-size:10.5px;color:var(--mut2);margin-top:4px;line-height:1.5}";
    // ===== 20 段 PEQ（261024-03 #5：文字对齐 + HIFI 交互） =====
    // 为什么弃 table：th/td 的列宽由内容撑开，表头与输入框天生不同宽（用户看到的"文字没对齐"）。
    // 现在表头与每一行共用同一个【内容无关】的列模板（px + fr，没有 auto）⟹ 列位置逐像素一致。
    // 表格与曲线同宽：列宽不至于被拉成"一大片空白输入框"，也不会跟上面的曲线错位
    //
    // 2026-10-26 BUG（用户截图：第 10 段「800 赫兹」与右侧「1.41」重叠、最右列「峰值 PK」被压窄）：
    //   ① 列模板用 minmax(0, Xfr) —— 下限是 **0**，grid 可以把列压到比内容还窄，
    //      输入框（width:100%）里的数字直接溢出到相邻列 ⟹ 视觉上「叠字」。
    //   ② max-width:720px 而设置页内容区宽 1180px ⟹ 6 列挤在左半边，放大问题①。
    //   修法：每列给**内容下界**（不是 0），并让表格吃掉可用宽度（保留上限，避免超宽屏拉散）。
    //   下界按实际内容取：序号 36 / 频率 112（"20.00 kHz" + 微调箭头）/ 增益 88（"-12.0 dB"）/
    //   Q 76（"0.71"）/ 类型 104（"峰值 PK" 四字 + 下拉箭头）/ 开关 40。
    //
    // 2026-10-27 R-5（大屏留白 + 波形比表格窄 200px）：上面这条"曲线和表格同宽"其实没做到 ——
    //   .peqwrap 上限 920px、.peqcv 上限 720px，两个**各写各的常数**，大屏下必然错位 200px，
    //   右边留一条空白。修法：两者共用一个 `--peqw`（同一个上限、同一处定义），
    //   结构上不可能再各写各的；波形侧再由 ResizeObserver 按实测宽度重算 viewBox（见 ui_script.h）。
    //   上限取 1280px：1600px 视口下设置页内容区约 1283px ⟹ 常态几乎铺满，超宽屏才收边，
    //   避免 6 列在 2560 屏上被 fr 拉成"一大片空白输入框"。
    //   ⚠️ 口径：本地 peqSvgPoint() 用 getBoundingClientRect() 按比例映射，CSS 拉伸**不会**让
    //   拖拽点错位（实测 scaleX==scaleY，等比缩放）。这条改动解决的是视觉一致性/信息密度，
    //   **不是**修拖拽 bug —— 拖拽映射判据只做回归，不当成功劳。
    h += ":root{--peqw:1280px}";
    h += ".peqwrap{--peqcols:36px minmax(112px,1.25fr) minmax(88px,1fr) minmax(76px,.9fr) minmax(104px,1.1fr) 40px;width:100%;max-width:var(--peqw);box-sizing:border-box}";
    h += ".peqhd,.peqr{display:grid;grid-template-columns:var(--peqcols);gap:0 8px;align-items:center}";
    // 表头必须跟数据行【同一个滚动容器、同一个内容宽度】：否则滚动条宽度 + 表头自带边框
    // 会让两边的可用宽度差 8~10px，fr 列随之变宽，逐列中心偏差线性放大到 9px（实测 1.7/4.9/7.7/9.0）。
    h += ".peqhd{position:sticky;top:0;z-index:3;background:var(--peq-hd);border-bottom:1px solid var(--line);padding:7px 8px;font-size:11px;font-weight:600;color:var(--mut2);letter-spacing:.2px}";
    h += ".peqhd>span{padding:0 6px;white-space:nowrap}";
    h += ".peqhd>.num,.peqc.num{text-align:right}";
    h += ".peqhd>.c,.peqc.c{text-align:center}";
    h += ".peqrows{max-height:340px;overflow:auto;border:1px solid var(--line);border-radius:8px}";
    h += ".peqr{padding:3px 8px;border-bottom:1px solid rgba(255,255,255,.05);background:var(--peq-r1)}";
    h += ".peqr{--peq-row-bg:var(--peq-r1);background-color:var(--peq-row-bg)}";
    h += ".peqr:nth-child(even){--peq-row-bg:var(--peq-r2);background-color:var(--peq-row-bg)}";
    h += ".peqr:last-child{border-bottom:0}";
    // 高亮与不透明行底色混合，结果仍为不透明色；不改全局输入框变量。
    h += ".peqr:hover,.peqr:focus{outline:0;background-color:color-mix(in srgb,var(--txt) 6%,var(--peq-row-bg))}";
    h += ".peqr.sel{background-color:color-mix(in srgb,var(--acc) 16%,var(--peq-row-bg));box-shadow:inset 2px 0 0 var(--acc)}";
    h += ".peqn{font-family:ui-monospace,Consolas,monospace;font-size:11px;color:var(--mut2);font-variant-numeric:tabular-nums;text-align:right;padding:0 6px}";
    h += ".peqr.sel .peqn{color:var(--acc-text);font-weight:700}";
    h += ".peqc{padding:0 6px;min-width:0}";
    // 覆盖 .sfld input 的 31px 高 / 7px 内边距（特异性 0,3,1 > 0,2,1）
    h += ".peqwrap .peqc input[type=text],.peqwrap .peqc input[type=number],.peqwrap .peqc select{width:100%;height:24px;min-height:24px;box-sizing:border-box;padding:0 6px;border-radius:5px;border:1px solid var(--line);background:var(--field);color:var(--txt);font-size:11.5px;font-family:inherit;line-height:22px;font-variant-numeric:tabular-nums}";
    // 2026-10-26：防「数字溢出到相邻列」—— 即使列宽够，超长内容（如手输 12345.6789）也会撑破。
    //   min-width:0 + text-overflow:ellipsis 让它在自己的框里被截断，绝不越界。
    h += ".peqwrap .peqc input[type=text],.peqwrap .peqc input[type=number]{text-align:right;min-width:0;text-overflow:ellipsis}";
    h += ".peqwrap .peqc input:focus,.peqwrap .peqc select:focus{outline:0;border-color:var(--acc);box-shadow:0 0 0 2px var(--acc-weak)}";
    h += ".peqwrap .peqc input[type=checkbox]{width:14px;height:14px;min-height:0;margin:0;accent-color:var(--acc)}";
    // R-5：波形与表格共用 --peqw（同一个上限）⟹ 宽度恒等，大屏不再留 200px 空白。
    // box-sizing:border-box 让 10px 左右内边距 + 1px 边框算在宽度里，否则 .peqcv 会比
    // .peqwrap 宽 22px（内容盒 vs 边框盒），判据要求差值 ≤ 2px。
    h += ".peqcv{position:relative;width:100%;max-width:var(--peqw);box-sizing:border-box;background:var(--field);border:1px solid var(--line);border-radius:8px;padding:6px 10px 2px;user-select:none}";
    h += ".peqcv svg.peqsvg{display:block;width:100%;height:auto;touch-action:none}";
    h += ".peqnode{fill:var(--acc);stroke:var(--bg);stroke-width:1.4;cursor:ns-resize}";
    h += ".peqnode:hover,.peqnode.on{fill:var(--acc2);stroke-width:2}";
    h += ".peqnode.off{fill:var(--mut2);opacity:.5}";
    h += ".peqhit{fill:transparent;cursor:ns-resize}";
    h += ".peqtip{position:absolute;z-index:6;pointer-events:none;background:var(--toast);border:1px solid var(--line);border-radius:7px;padding:4px 8px;font-size:11px;color:var(--txt);box-shadow:0 6px 18px var(--shadow);white-space:nowrap;opacity:0;transition:opacity .1s}";
    h += ".peqtip.on{opacity:1}";
    h += ".peqlegend{display:flex;gap:14px;flex-wrap:wrap;font-size:10.5px;color:var(--mut2);padding:5px 2px 0}";
    h += ".peqlegend b{color:var(--txt2);font-weight:600}";
    // 261024-04 #3：PEQ 旁路的语义必须一眼看懂 —— 组标题下常驻一行「PEQ 当前：生效 / 已旁路」。
    // 生效用正文色（不是绿色：绿色在本项目里已经专指 bit-perfect / GPU），旁路用弱化色。
    h += ".peqstat{display:flex;align-items:center;gap:8px;font-size:12px;color:var(--txt)}";
    // 2026-10-30：EQ 状态消息行。定高 + 单行省略 ⟹ 文案再长也不改变工具条高度，
    // 拖节点时曲线/表格不会被"撑下去"（真机实测曾被撑动 31px，看起来就是排版在抖）。
    h += ".peqmsg{display:block;flex:1 1 100%;min-width:0;height:18px;line-height:18px;margin-top:2px;font-size:11.5px;color:var(--mut2);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}";
    h += ".peqstat #peqStatTxt{min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}";
    h += ".peqstat .tag{font-size:10.5px;font-weight:700;letter-spacing:.3px;padding:2px 8px;border-radius:9px;border:1px solid var(--line);background:var(--hov);color:var(--txt2);flex:none}";
    h += ".peqstat.bypass{color:var(--mut)}";
    h += ".peqstat.bypass .tag{color:var(--mut2);border-style:dashed}";
    h += ".peqstat .sub{font-size:11px;color:var(--mut2)}";

    // 2026-10-24（用户 261024-01 #5）：「密码框跟其他框样式不一样」的根因 ——
    // 旧选择器只列了 text/number，password 完全没命中任何一条规则 ⟹ 落到浏览器默认样式
    // （无内边距、方角、原生边框、宽度不铺满）。这里把所有文本类 input 一起列全，逐项对齐。
    h += ".sfld select,.sfld input[type=text],.sfld input[type=number],.sfld input[type=password],.sfld input[type=url],.sfld input[type=search]{width:100%;padding:7px 10px;border-radius:8px;border:1px solid var(--line);background:var(--field);font-size:12px;font-family:inherit;line-height:1.45;color:var(--txt);transition:.15s;min-height:31px}";
    h += ".sfld select:focus,.sfld input:focus{outline:0;border-color:var(--acc);box-shadow:0 0 0 3px var(--acc-weak)}";
    h += ".sfld input::placeholder{color:var(--mut2);opacity:1}";
    // 2026-10-24（用户 261024-01 #7）：长说明不再铺在页面上 —— 收进 (?) 图标，hover/focus 才显示。
    h += ".tip{display:inline-flex;align-items:center;justify-content:center;width:15px;height:15px;margin-left:5px;border-radius:50%;border:1px solid var(--line2,var(--line));color:var(--mut2);font-size:9.5px;font-weight:700;line-height:1;cursor:help;vertical-align:1px;position:relative;user-select:none;flex:none}";
    h += ".tip:hover,.tip:focus{border-color:var(--acc);color:var(--acc);outline:0}";
    // 气泡仍由伪元素渲染；JS 按视口与所有滚动/裁剪祖先的交集定位，不放开 .sbody 的溢出。
    // 1.1.4-beta6（审计 L4）：隐藏状态的 tooltip 伪元素虽然 visibility:hidden，但绝对定位的
    // 大盒子仍然计入最近滚动祖先（.sbody）的 scrollWidth —— 设置页因此出现"看不见的横向溢出"
    // （1024 实测 799/789）。用 display:none 默认、hover/focus 才 display:block 彻底移除占位；
    // positionTip() 在 mouseover/focusin 里测量，此时 :hover/:focus 已经生效，测量仍然正确。
    h += ".tip::after{display:none;content:attr(data-tip);position:absolute;left:-10px;bottom:calc(100% + 8px);transform:translate(var(--tip-x,0px),var(--tip-y,0px));width:max-content;max-width:min(290px,var(--tip-max,290px));background:var(--bg3);color:var(--txt2);border:1px solid var(--line);border-radius:9px;padding:8px 10px;font-size:11px;line-height:1.6;font-weight:400;white-space:normal;overflow-wrap:anywhere;text-align:left;box-shadow:0 10px 28px var(--shadow);opacity:0;visibility:hidden;transition:opacity .12s;z-index:40;pointer-events:none}";
    h += ".tip.tip-r::after{left:auto;right:-10px}";
    h += ".tip.tip-d::after{bottom:auto;top:calc(100% + 8px)}";
    h += ".tip:hover::after,.tip:focus::after{display:block;opacity:1;visibility:visible}";
    h += "@media (max-width:1200px){.tip::after{max-width:min(240px,42vw,var(--tip-max,240px))}}";
    h += ".sfld.wide{grid-column:1/-1}";
    h += ".sfld .chk{margin:0}";
    // 元数据「高级选项」：左右两列卡片（左=数据源，右=DeepSeek 接入 + 标签写回）。
    // 2026-10-23 用户 261023-04 #3：原来左边只有一行按钮、右边一整竖排，左右失衡又挤。
    h += ".meta-adv-grid{display:grid;grid-template-columns:minmax(0,1fr) minmax(0,1fr);gap:16px;align-items:start}";
    h += ".meta-card{border:1px solid var(--line);border-radius:10px;background:var(--bg2);padding:14px 16px;min-width:0}";
    h += ".meta-card .mh{display:flex;align-items:baseline;gap:8px;font-size:12.5px;font-weight:650;color:var(--txt);margin-bottom:10px;padding-bottom:8px;border-bottom:1px solid var(--line)}";
    h += ".meta-card .mh.sub{margin-top:16px}";
    h += ".meta-src-grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(210px,1fr));gap:10px 14px}";
    h += ".meta-card .chk{margin-bottom:0}";
    // 2026-10-24 #5：DeepSeek API Key 也是 password，之前落在 .sfld 之外没有任何输入框样式
    //（和内嵌表单里那个密码框同病）。同样逐项对齐到文本框。
    h += ".meta-card input[type=text],.meta-card input[type=password]{width:100%;padding:7px 10px;border-radius:8px;border:1px solid var(--line);background:var(--field);font-size:12px;font-family:inherit;line-height:1.45;color:var(--txt);min-height:31px;transition:.15s}";
    h += ".meta-card input:focus{outline:0;border-color:var(--acc);box-shadow:0 0 0 3px var(--acc-weak)}";
    h += "@media (max-width:1100px){.meta-adv-grid{grid-template-columns:1fr}}";
    // 官方推荐预设卡片
    // ⚠️ 注意：`.preset-card` 这个类名被**两处**共用 ——
    //   ① 快速开始页的「官方推荐预设」卡（presetCardHtml()，id=presetCard）
    //   ② 设置页 PCM 页签的**滤波器预设列表**（每项一个 .preset-card，见 ui_script.h ~6823）
    //   所以不能改 .preset-card 的公共 margin（会连带影响②的列表间距）。
    //   2026-10-26（用户实测：快速开始页预设卡与「常用入口」之间留白 48px 过大）：
    //   那 48px = .am-home gap:16 + .preset-card margin-bottom:18 + 标题 inline margin-top:14。
    //   修法：只在**快速开始页容器内**把该卡的 margin 归零，间距交给 .am-home 的 gap 统一管。
    h += ".preset-card{margin-bottom:18px;border:1px solid var(--line);border-radius:12px;background:var(--bg2);overflow:hidden}";
    h += ".am-home .preset-card{margin-bottom:0}";
    h += ".preset-card-head{display:flex;align-items:center;justify-content:space-between;padding:11px 16px;border-bottom:1px solid var(--line);background:var(--bg3)}";
    h += ".preset-card-title{font-size:13px;font-weight:650;color:var(--txt);display:flex;align-items:center;gap:8px}";
    h += ".preset-caps-line{font-size:12px;color:var(--txt2);padding:9px 16px;border-bottom:1px solid var(--line);background:var(--field);display:flex;align-items:center;gap:6px}";
    h += ".preset-grid{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:12px;padding:14px 16px}";
    h += "@media (max-width:920px){.preset-grid{grid-template-columns:1fr}}";
    h += ".preset-btn{display:flex;flex-direction:column;align-items:flex-start;text-align:left;padding:12px 14px;border-radius:10px;border:1px solid var(--line);background:var(--field);color:var(--txt);cursor:pointer;transition:all .15s ease;min-height:76px;width:100%}";
    h += ".preset-btn:hover{border-color:var(--acc);background:var(--hov);transform:translateY(-1px);box-shadow:0 3px 12px var(--shadow)}";
    h += ".preset-btn.on{border-color:var(--acc);background:var(--acc-weak);box-shadow:0 0 0 1.5px var(--acc)}";
    h += ".preset-btn:active{transform:translateY(0)}";
    h += ".preset-btn-top{display:flex;align-items:center;justify-content:space-between;width:100%;margin-bottom:6px}";
    h += ".preset-btn-title{font-size:13px;font-weight:650;color:var(--txt)}";
    h += ".preset-btn-badge{font-size:11px;color:var(--warn);font-weight:600}";
    h += ".preset-btn-sub{font-size:11.5px;line-height:1.45;color:var(--mut)}";
    // 设置页分页（按功能组织为 Inputs / Outputs / PCM / SDM / Advanced）
    // 2026-10-26（用户「上边栏要贴合 UI」）：.stabs 不再 sticky —— 它现在是**固定行**，
    //   由 #setpage 的 flex 列布局保证它不随内容滚动。
    //   padding 用 24px 与 .sbody 的左右 padding 完全一致 ⟹ 页签条背景整行铺满，
    //   滚动时不会再看到内容从两侧穿出来（旧做法的"露底"）。
    //   background 仍留着，用于 scrollbar 出现时的兜底。
    h += ".stabs{display:flex;flex-wrap:wrap;gap:4px;padding:14px 24px 12px;margin:0;border-bottom:1px solid var(--line);background:var(--bg);z-index:6;flex:none}";
    h += ".stab{padding:7px 15px;border-radius:8px;font-size:12px;color:var(--mut);border:1px solid transparent;transition:.13s}";
    h += ".stab:hover{background:var(--hov);color:var(--txt2)}";
    h += ".stab.on{background:var(--acc-weak);color:var(--acc-text);border-color:rgba(59,130,246,.32);font-weight:600}";
    // 2026-10-26（用户「保存/恢复默认做进各个页面里」）：
    //   .spane.on 用 flex 列 + .setfoot{margin-top:auto}。
    //   为什么还要 auto：把保存栏放进每页末尾之后，短页（实测 meta 内容只有 248px、
    //   可视 564px）会出现"保存栏贴在内容后、下面一大片空白"的观感，像悬在半空。
    //   margin-top:auto 让它在**内容不满一屏时**被推到页签内容区底部；
    //   内容超过一屏时 auto 不产生额外空间，它自然排在内容末尾跟着滚。
    //   这既满足"做进各页面里"（它属于该页签自己的 DOM），又不会有悬空感。
    h += ".spane{display:none}.spane.on{display:flex;flex-direction:column;min-height:100%;box-sizing:border-box}";
    h += ".trimgrid{display:grid;grid-template-columns:repeat(auto-fill,minmax(148px,1fr));gap:10px}";
    // 2026-10-24（用户 261024-01 #5）：流媒体多服务器列表 + 行内操作
    h += ".srvlist{display:flex;flex-direction:column;gap:8px}";
    h += ".srvrow{display:grid;grid-template-columns:9px minmax(0,1fr) auto;align-items:center;gap:9px 12px;padding:10px 13px;border:1px solid var(--line);border-radius:10px;background:var(--field);transition:.13s}";
    h += ".srvrow.on{border-color:var(--acc);background:var(--hov);box-shadow:0 0 0 1px var(--acc-weak)}";
    h += ".srvrow:hover{background:var(--hov)}";
    h += ".srvrow.on:hover{background:var(--hov2,var(--hov))}";
    h += ".srvdots{width:9px;height:9px;border-radius:50%;background:var(--track);flex:none}";
    h += ".srvrow.on .srvdots{background:var(--ok);box-shadow:0 0 9px var(--ok-line)}";
    h += ".srvmain{min-width:0}";
    h += ".srvname{display:flex;align-items:center;gap:7px;font-size:12.5px;font-weight:650;color:var(--txt);min-width:0}";
    h += ".srvname .nm{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}";
    h += ".srvurl{font-size:11px;color:var(--mut2);margin-top:3px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}";
    h += ".srvacts{display:flex;gap:6px;align-items:center;flex-wrap:wrap;justify-content:flex-end}";
    h += ".srvtag{font-size:10px;font-weight:600;letter-spacing:.2px;padding:2px 8px;border-radius:9px;border:1px solid var(--line);background:var(--hov);color:var(--mut2);white-space:nowrap}";
    h += ".srvtag.on{background:var(--ok-bg);border-color:var(--ok-line);color:var(--ok-text)}";
    h += ".srvtag.kind{background:var(--acc-weak);border-color:rgba(59,130,246,.28);color:var(--acc-text)}";
    h += ".srvbtn{font-size:11.5px;color:var(--mut);padding:4px 9px;border-radius:7px;border:1px solid transparent;transition:.13s;white-space:nowrap}";
    h += ".srvbtn:hover{background:var(--hov);color:var(--txt);border-color:var(--line)}";
    h += ".srvbtn.pri{color:var(--acc-text);border-color:rgba(59,130,246,.3);background:var(--acc-weak)}";
    h += ".srvbtn.pri:hover{color:var(--acc-text);background:var(--acc-weak);border-color:var(--acc)}";
    h += ".srvbtn.del:hover{color:var(--danger);border-color:var(--danger)}";
    h += ".srvempty{padding:16px;text-align:center;color:var(--mut2);font-size:12px;border:1px dashed var(--line);border-radius:10px;background:var(--hov)}";
    h += ".srvform{display:grid;grid-template-columns:repeat(auto-fill,minmax(220px,1fr));gap:12px 18px;margin-top:12px;padding:14px 15px;border:1px solid var(--acc);border-radius:10px;background:var(--hov)}";
    h += ".srvform .sfld.wide{grid-column:1/-1}";
    h += ".srvform .mh{grid-column:1/-1;display:flex;align-items:center;gap:8px;font-size:12px;font-weight:650;color:var(--txt);margin-bottom:2px}";
    h += "@media (max-width:820px){.srvrow{grid-template-columns:9px minmax(0,1fr)}.srvacts{grid-column:2/-1;justify-content:flex-start}}";
    // 本地音乐库统计条（信息密度：一眼看到规模与上次扫描结果，不再靠一段说明）
    h += ".libstats{display:grid;grid-template-columns:repeat(auto-fill,minmax(150px,1fr));gap:10px 14px;font-size:11.5px;color:var(--txt2)}";
    h += ".libstats .it{background:var(--field);border:1px solid var(--line);border-radius:9px;padding:9px 12px;min-width:0}";
    h += ".libstats .lbl{display:block;font-size:10px;color:var(--mut2);margin-bottom:3px}";
    h += ".libstats .val{font-weight:650;font-size:14px;color:var(--txt);font-variant-numeric:tabular-nums;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}";
    h += "@media (max-width:1100px){#crumb,#sub{display:none}.search{max-width:320px}}";
    // 1.1.4-beta6：1024 档顶栏优先级 —— 页标题完整可见，搜索与计数先让位。
    h += "@media (max-width:1120px){.pcnt{max-width:120px}.search{flex:0 1 240px;min-width:120px}.top{gap:9px;padding:0 18px 0 22px}}";
    // 2026-10-26 B-2：margin-top:auto 让保存栏在"内容不满一屏"时也贴到视口底部。
    //   sticky 保留作为"内容超过一屏"时的兜底（粘在滚动容器底边）。
    // 2026-10-26（用户「保存设置跟恢复默认按钮要做进各个页面里」）：
    //   保存栏不再是"粘在滚动区底部的浮层"，而是**每个页签内容的一部分**（JS 克隆进 .spane）。
    //   因此不再需要 position:sticky / margin-top:auto —— 它就老老实实排在内容末尾。
    //   间距改成上下各 16px，与 .sgroup 的 22px 底部间距协调，视觉上是一块"页脚动作区"。
    // margin-top:16px 是最小间距；.spane.on 是 flex 列时，auto 会把保存栏推到该页底部。
    // 用 margin-top:auto 时 16px 会失效，所以改用 padding-top 保证最小间距。
    // 1.1.4.1：保存栏恢复为每个页签内容末尾的静态元素（去掉 position:sticky），随页面自然滚动，
    // 不再固定吸底遮挡页签下方的表单控件；短页仍由 .spane.on 的 flex 列 + margin-top:auto 推到底部。
    h += ".setfoot{display:flex;gap:10px;align-items:center;padding:14px 2px 6px;margin-top:auto;background:transparent;border-top:1px solid var(--line);z-index:6}";
    // 诊断 / 流媒体两页不放保存栏：它们的动作全部即时生效，没有"待保存"的概念
    //（2026-10-24 #5 与评审 #12 的既有决策，本次改成"每页各一份"后仍要保留这条）。
    h += ".spane[data-g=diag] .setfoot,.spane[data-g=stream] .setfoot{display:none}";
    h += ".setfoot .sp{flex:1}";
    h += ".meter-bar{height:6px;border-radius:3px;background:var(--track);overflow:hidden;position:relative;margin:4px 0 2px}";
    h += ".meter-val{height:100%;width:0%;background:linear-gradient(90deg,var(--acc),#22c55e);transition:width .12s ease;border-radius:3px}";
    h += ".meter-val.clip{background:var(--err)}";
    // 2026-10-23 用户 261023-04 #10/#12：「采集/投放实时状态」原来是一个 260px 宽的窄列里再套
    // auto-fill 网格 —— 外层 .sgbody 把整块塞进单个网格单元，内层只剩 1 列，于是所有指标竖排成长条。
    // 修法：① 标记里给状态网格加 .sfld.wide（跨满 .sgbody 所有列）；② 卡片横向 auto-fill（宽屏 4~6 个/行、
    // 窄屏自动换行）；③ 每卡「小标题 + 大数值」两级字号，数值用 tabular-nums 对齐。
    h += ".in-stat-grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(200px,1fr));gap:10px 14px;font-size:11.5px;color:var(--txt2)}";
    h += ".in-stat-item{background:var(--field);padding:10px 13px;border-radius:9px;border:1px solid var(--line);min-width:0}";
    h += ".in-stat-item .lbl{display:block;font-size:10px;color:var(--mut2);margin-bottom:4px;letter-spacing:.2px}";
    h += ".in-stat-item .val{font-weight:650;font-variant-numeric:tabular-nums;font-size:15px;line-height:1.3;color:var(--txt)}";
    h += ".in-stat-item .val.sm{font-size:12px;font-weight:600;word-break:break-all}";
    h += "@media (max-width:1200px){.in-stat-grid{grid-template-columns:repeat(auto-fill,minmax(160px,1fr))}}";
    // 收藏 / EQ 卡片 / 调音卡片 / 芯片 / 排序
    h += ".fav-btn{background:none;border:none;cursor:pointer;padding:2px 4px;display:inline-flex;align-items:center;justify-content:center;color:var(--mut2);border-radius:4px;transition:color .15s,transform .1s}";
    h += ".fav-btn:hover{color:#e05666;transform:scale(1.15)}";
    h += ".fav-btn.on{color:#e05666}";
    h += ".fav-btn.on svg{fill:#e05666;stroke:#e05666}";
    // 2026-10-26（B-3）：曲目行「+」入队按钮。
    // 默认**不是** opacity:0 —— 本轮判据要求入口"看得见"：只有右键、没有任何视觉提示，
    // 等于没有入口（用户不会去右键试）。这里用低对比度常显 + hover 变亮：
    // 47 行的专辑列表里既一眼能发现，又不抢走曲名的注意力。
    h += ".add-btn{display:inline-flex;align-items:center;justify-content:center;width:22px;height:22px;border-radius:6px;border:1px solid var(--line);background:transparent;color:var(--mut);font-size:15px;font-weight:600;line-height:1;cursor:pointer;padding:0;opacity:.62;transition:opacity .12s,color .12s,border-color .12s,background .12s}";
    h += ".trow:hover .add-btn{opacity:1}";
    h += ".add-btn:hover{color:var(--acc);border-color:var(--acc);background:var(--hov);opacity:1}";
    h += ".add-btn:active{transform:scale(.92)}";
    h += ".add-btn:focus-visible{opacity:1;outline:2px solid var(--acc);outline-offset:1px}";
    h += ".model-card{background:var(--card);border:1px solid var(--line);border-radius:8px;padding:12px 14px;cursor:pointer;transition:all .15s ease}";
    h += ".model-card:hover{border-color:var(--acc);background:var(--hov)}";
    h += ".model-card.active{border-color:var(--acc);box-shadow:0 0 0 1.5px var(--acc);background:var(--hov)}";
    h += ".preset-card{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:14px 16px;display:flex;flex-direction:column;justify-content:space-between;transition:all .15s ease;cursor:pointer}";
    h += ".tc-curve{padding:2px 0}";
    h += ".tc-curve svg{max-width:100%}";
    h += ".preset-card:hover{border-color:var(--line2);box-shadow:0 2px 10px rgba(0,0,0,.08)}";
    h += ".preset-card.active{border-color:var(--acc);box-shadow:0 0 0 2px var(--acc);background:var(--hov)}";
    h += ".brand-chip{font-size:12px;padding:5px 12px;border-radius:16px;background:var(--hov);border:1px solid var(--line);color:var(--txt);cursor:pointer;transition:all .15s}";
    h += ".brand-chip:hover{border-color:var(--acc);color:var(--acc)}";
    h += ".track-sort{font-size:12px;height:26px;background:var(--hov);border:1px solid var(--line);border-radius:5px;color:var(--txt);padding:0 8px;cursor:pointer}";
    // 滚动条
    h += "::-webkit-scrollbar{width:9px;height:9px}::-webkit-scrollbar-thumb{background:var(--track);border-radius:5px}";
    h += "::-webkit-scrollbar-track{background:transparent}";
    h += "</style></head><body>";
    h += "<div id=app>";
    // ---------- 侧栏（Apple Music 风格：通顶全高 · 图标着珊瑚红 · 品牌徽标贴底） ----------
    // 结构顺序：side-top（红绿灯安全区）→ 曲库分组 → 播放分组 → 弹性占位 → 系统分组 → 品牌徽标。
    // 品牌区从**顶部移到最底部**（Apple Music 左下角的个人徽标就在最底下），
    // 这样侧栏顶部只留导航，视觉重心与 Apple Music 一致。
    h += "<div class=side>";
    h += "<div class=side-top id=sideTop></div>";
    h += "<div class=sec>资料库</div>";
    h += "<div class='nav on' data-v=albums><svg viewBox='0 0 24 24' fill='none' stroke='currentColor' stroke-width='1.8'><circle cx='12' cy='12' r='9'/><circle cx='12' cy='12' r='2.5'/></svg>专辑</div>";
    h += "<div class=nav data-v=artists><svg viewBox='0 0 24 24' fill='none' stroke='currentColor' stroke-width='1.8'><circle cx='12' cy='8' r='3.6'/><path d='M4.5 20.5c0-4.1 3.4-6.8 7.5-6.8s7.5 2.7 7.5 6.8'/></svg>艺术家</div>";
    // 2026-10-23 用户 261023-04 #9：「古典作品」不再占左导航（作品/版本推荐入口移到单曲页「作品」tab）。
    // 实现仍保留 loadWorksView/openWorkVersions/renderWorkVersions，只是不再有导航入口。
    h += "<div class=nav data-v=tracks><svg viewBox='0 0 24 24' fill='none' stroke='currentColor' stroke-width='1.8'><path d='M14.5 4.5v11.2'/><circle cx='12' cy='17.5' r='2.8'/><path d='M14.5 4.5c2.6.6 4 2 4.5 4.2'/></svg>曲目</div>";
    h += "<div class=nav data-v=files><svg viewBox='0 0 24 24' fill='none' stroke='currentColor' stroke-width='1.8'><path d='M3 7.5a2 2 0 012-2h4l1.8 2H19a2 2 0 012 2v8a2 2 0 01-2 2H5a2 2 0 01-2-2z'/></svg>文件夹</div>";
    h += "<div class=nav data-v=remote><svg viewBox='0 0 24 24' fill='none' stroke='currentColor' stroke-width='1.8'><path d='M7 18a4.5 4.5 0 010-9 6 6 0 0111.6 1.6A3.7 3.7 0 0118 18z'/></svg>流媒体</div>";
    // 2026-10-23 用户 261023-04 #2：EQ 与房间校正**不再留在左导航**，改为设置页的一个页签（data-g=eq）。
    // （261023-03 曾把它做成独立主导航页；本轮用户明确要求「放到设置里面单开一页，不是放到主页里面」。）
    h += "<div class=sec>播放列表</div>";
    h += "<div class=nav data-v=queue><svg viewBox='0 0 24 24' fill='none' stroke='currentColor' stroke-width='1.8'><path d='M4 6h10M4 12h10M4 18h7'/><path d='M17 15.5V7l4-1v8.5'/><circle cx='16' cy='16.5' r='1.6' fill='currentColor' stroke='none'/><circle cx='20' cy='15' r='1.6' fill='currentColor' stroke='none'/></svg>播放队列</div>";
    h += "<div class=nav data-v=recent><svg viewBox='0 0 24 24' fill='none' stroke='currentColor' stroke-width='1.8'><circle cx='12' cy='12' r='8.5'/><path d='M12 7.2V12l3.2 2'/></svg>最近播放</div>";
    h += "<div class=nav data-v=favs><svg viewBox='0 0 24 24' fill='none' stroke='currentColor' stroke-width='1.8'><path d='M20.84 4.61a5.5 5.5 0 00-7.78 0L12 5.67l-1.06-1.06a5.5 5.5 0 00-7.78 7.78l1.06 1.06L12 21.23l7.78-7.78 1.06-1.06a5.5 5.5 0 000-7.78z'/></svg>我的最爱</div>";
    h += "<div id=sqList class=sqlist></div>";
    h += "<div class=sec>音频引擎</div>";
    // 2026-10-25（用户要求「这部分功能我感觉可以单做一个导航菜单」）：
    // 原来三张海报卡（无损音乐库 / 独占直通引擎 / PEQ 与 OPRA）+ 四格快捷入口
    // 挤在**专辑页的空态**里 —— 一旦导入音乐就永远看不到了，而且专辑页不该塞输出设备/EQ 入口。
    // 现在独立成「音频工作站」导航页，任何曲库状态下都能进。
    h += "<div class=nav data-v=station><svg viewBox='0 0 24 24' fill='none' stroke='currentColor' stroke-width='1.8'><rect x='3' y='4' width='18' height='12' rx='2'/><path d='M7 20h10M12 16v4'/><path d='M7 11l2.5-2.5L12 11l2.5-2.5L17 11'/></svg>快速开始</div>";
    h += "<div class=nav data-v=settings><svg viewBox='0 0 24 24' fill='none' stroke='currentColor' stroke-width='1.8'><circle cx='12' cy='12' r='3.2'/><path d='M12 3.5v2.2M12 18.3v2.2M4.4 7.9l1.9 1.1M17.7 15l1.9 1.1M4.4 16.1l1.9-1.1M17.7 9l1.9-1.1'/></svg>设置</div>";
    h += "<div class=sp></div>";
    // 品牌徽标栏：贴侧栏最底（像 Apple Music 左下角个人徽标），常驻显示当前版本号（单一真相源 RLPLAYER_VERSION）。
    // 1.1.3.2：logo 用内嵌 /favicon.png（黑底白声波，与 Dock 图标同源），alt 给无障碍读屏用。
    h += "<div class=side-brand id=sideBrand><img class=logo src=/favicon.png alt='RLPlayer' draggable=false><div class=ttl>RLPlayer<span class=ver-badge id=appVer>v" RLPLAYER_VERSION "</span><small>HI-FI AUDIO ENGINE</small></div></div>";
    h += "</div>";

    // ---------- 顶栏（位于第 2 列起，品牌移至侧栏） ----------
    h += "<div class=top id=topbar>";
    h += "<b id=pth class=ptitle>专辑</b><span id=cnt class=pcnt></span>";
    h += "<div class=search><svg width=14 height=14 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2><circle cx='11' cy='11' r='7'/><path d='M20 20l-3.5-3.5'/></svg>";
    h += "<input id=q placeholder='搜索专辑 / 艺术家 / 曲目…' autocomplete=off spellcheck=false>";
    h += "<button id=qClear class=q-clear title='清空搜索' style='display:none'>&times;</button></div><div class=sp></div>";
    h += "<span id=tools class=ptools></span>";
    h += "<div class=themes><button class=sw data-theme=light title='浅色'></button>";
    h += "<button class='sw on' data-theme=dark title='深色'></button><button class=sw data-theme=blue title='浅蓝'></button></div>";
    h += "<button class=ibtn id=bHelp title='快捷键与技巧'><svg width=16 height=16 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2><circle cx='12' cy='12' r='9'/><path d='M9.5 9a2.5 2.5 0 015 .5c0 1.5-2.5 2-2.5 3.5'/><circle cx='12' cy='17' r='.7' fill='currentColor'/></svg></button>";
    h += "<button class=ibtn id=bScan title='重新扫描音乐库'><svg width=16 height=16 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2><path d='M21 12a9 9 0 1 1-3-6.7'/><path d='M21 4v5h-5'/></svg></button>";
    h += "<button class=ibtn id=tq title='显示或隐藏队列' style='position:relative'><svg width=17 height=17 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2><path d='M4 6h16M4 12h16M4 18h10'/></svg><span id=tqBadge class=nav-badge style='display:none'></span></button>";
    h += "<div class=wctl><button class=wbtn id=wMin title='最小化'><svg viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2><path d='M5 12h14'/></svg></button>";
    h += "<button class=wbtn id=wMax title='最大化'><svg viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2><rect x='6' y='6' width='12' height='12' rx='1.5'/></svg></button>";
    h += "<button class='wbtn close' id=wClose title='关闭'><svg viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2><path d='M6 6l12 12M18 6L6 18'/></svg></button></div></div>";

    // ---------- 主区 ----------
    h += "<div class=main>";
    h += "<div class=scanbar id=scanbar style='display:none'><i id=scanfill></i></div>";
    h += "<div id=list></div>";
    h += "<div id=setpage></div>";
    h += "</div>";

    // ---------- 右侧（只在浏览 / 队列 / 最近播放时显示） ----------
    h += "<div id=right><div class=rhead>";
    h += "<button class='rtab on' data-t=q>队列</button><button class=rtab data-t=l>歌词</button>";
    h += "<span class=sp></span><span class=cnt id=rcnt></span>";
    // 2026-10-28（用户要求）：队列面板右上角的 ✕ 图标改成文字「清除」——图标看不出是
    // 清空队列还是关闭面板。宽度改为自适应（.ibtn 是固定 32px，会挤断文字），高度沿用 26px。
    h += "<button class=ibtn id=qclr title='清空队列' style='width:auto;min-width:46px;height:26px;padding:0 9px;font-size:11.5px;line-height:1;white-space:nowrap'>清除</button></div>";
    h += "<div class=rbody><div id=qlist></div><div id=lyricbox style='display:none'></div></div>";
    h += "</div>";

    // 参数控件只作为【状态源】存在（隐藏）。可见入口统一在设置页，
    // 免得右边和设置页各有一份、两边不一致（本轮用户反馈的就是这个问题）。
    h += "<div id=quickCtl style='display:none'>";
    h += "<select id=sDSD>";
    h += "<option value=0>PCM</option>";
    h += "<option value=dop64>DSD64 · DoP</option><option value=dop128>DSD128 · DoP</option>";
    h += "<option value=dop256>DSD256 · DoP</option><option value=dop512>DSD512 · DoP</option>";
    h += "<option value=dop1024>DSD1024 · DoP</option>";
    h += "<option value=nat64>DSD64 · Native</option><option value=nat128>DSD128 · Native</option>";
    h += "<option value=nat256>DSD256 · Native</option><option value=nat512>DSD512 · Native</option>";
    h += "<option value=nat1024>DSD1024 · Native</option>";
    h += "</select>";
    h += "<div id=devName></div>";
    // 首次默认 = follow（跟随系统）。理由见 src/audio/rate_pick.h 的 "follow" 注：
    // 默认 max 会挑设备最高率（例如 384k），而声卡当前配置常常是 48k，独占按 384k
    // 开流在某些设备上直接不出声（用户 2026-10-22 功能1 的原话）。
    h += "<select id=sRate><option value=max>自动（设备最高）</option><option value=follow>跟随系统</option><option value=src>源采样率</option>";
    for (int r : {44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000, 1411200, 1536000}) {
        h += "<option value=" + std::to_string(r) + ">" + std::to_string(r) + "</option>";
    }
    h += "</select>";
    h += "<select id=sFilt>FILTER_OPTS</select>";
    h += "<select id=sFiltNx>FILTER_OPTS</select>";
    h += "<select id=sShap>SHAPER_OPTS</select>";
    h += "<input id=sBuf type=number value=100>";
    h += "<input type=checkbox id=sLoud><input type=checkbox id=sIsp checked><input type=checkbox id=s2s checked>";
    h += "<select id=sGpu><option value=auto>自动</option><option value=amd>AMD</option><option value=nvidia>NVIDIA</option><option value=off>关闭</option></select>";
    h += "<input type=checkbox id=sShuf>";
    // 2026-10-27（R-4）：四态播放模式。原来只有 0/1/2 三态，随机是另一个独立开关 ⟹ 两套真相。
    // 现在 value 与后端 /api/playmode 的 mode 一一对应（0=顺序 1=列表循环 2=单曲循环 3=随机）。
    h += "<select id=sRep><option value=0>顺序播放</option><option value=1>列表循环</option><option value=2>单曲循环</option><option value=3>随机播放</option></select>";
    h += "<input id=sRoot>";
    h += "<button id=bAddRoot></button><button id=bRescan></button>";
    h += "<div id=roots2></div>";
    h += "<button id=bUpnp></button><button id=bNet></button><div id=upnpList></div><div id=netMsg></div>";
    // 流媒体服务器控件已移到「高级」页（这里不再保留副本，避免重复 id）
    h += "</div>";

    // ---------- 播放条 ----------
    // 2026-10-26 BUG（用户截图：底栏「正在播放」红框里 4 行文字挤成一团、溢出卡片）：
    //   .tx 里原本有 **4 个 div**（npt 曲名 / npart 艺术家·专辑 / nps 播放状态+采样率 / npNextTrack 下一首），
    //   但 .bar 只有 66px 高、.cv2 封面 44px ⟹ 13px+11px+11px+11px 的行高必然溢出。
    //   Apple Music 的底栏左侧**只有两行**：曲名 + 艺术家，技术信息不放底栏。
    //   修法：
    //     · 视觉上只留 2 行 —— npt（曲名）/ npart（艺术家）；
    //     · nps（播放中·44100Hz/24bit）与 npNextTrack（队列末尾·共N首）**保留 DOM 与赋值逻辑**
    //       （大量代码在写它们，删了会连带改一堆调用点），但用 CSS 隐藏，不再占行；
    //     · 采样率改由右侧已有的 #fmt（"44.1k/24"）承载，不丢信息；
    //     · 播放/暂停状态由中间那颗播放键的图标本身表达。
    h += "<div class=bar><div class='np' id=npOpen title='打开正在播放'>";
    // 2026-10-26 F-1/B-3：每行文本套一层 .mq 裁剪视口 + .mqi 滚动内容。
    //   #npt / #npart 仍是**唯一文本源**（原有 5+ 处赋值点全不动），
    //   由 ui_script.h 的 mqMount() 用 MutationObserver 同步到 .mqi 并按溢出量决定是否滚动。
    h += "<div class=cv2 id=cv></div><div class=tx>";
    h += "<div class=t1><span class=mq id=mqTitle><span class=mqi></span></span><span id=npt>未播放</span></div>";
    h += "<div class=t2><span class=mq id=mqArtist><span class=mqi></span></span><span id=npart></span></div>";
    h += "<div class='t2 boring' id=nps>选择一个专辑开始</div>";
    h += "<div class='t2 t-next boring' id=npNextTrack style='display:none' title='下一首'></div></div></div>";
    // 2026-10-23（用户 261023-02 #1）：底栏常驻 bit-perfect 徽标。
    // 2026-10-23（用户 261023-04 #1）：它**不能**再作为底栏 grid 的第 4 个子项（那会把控制组挤到最右、
    // 把右侧状态簇挤到第二行）。现在作为紧凑 chip 收进 .vol 状态簇，由 CSS 控制显隐与配色。
    h += "<div class=ctr><div class=keys>";
    // 循环方式（关 / 列表 / 单曲）：放在播放键左边，凑齐五个键
    h += "<button class=k id=bRep title='循环方式'><svg width=17 height=17 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2>";
    h += "<path d='M4 9V7a2 2 0 012-2h11'/><path d='M14 2.5L17.5 5 14 7.5'/><path d='M20 15v2a2 2 0 01-2 2H7'/><path d='M10 21.5L6.5 19 10 16.5'/></svg>";
    h += "<span id=repOne style='position:absolute;font-size:9px;font-weight:700;display:none'>1</span></button>";
    h += "<button class=k id=bPrev title='上一首'><svg width=17 height=17 viewBox='0 0 24 24' fill=currentColor><path d='M6 5h2v14H6zM20 5v14l-11-7z'/></svg></button>";
    h += "<button class='k big' id=bPause title='暂停 / 继续'><svg width=15 height=15 viewBox='0 0 24 24' fill=currentColor><path id=icP d='M7 5h4v14H7zM13 5h4v14h-4z'/></svg></button>";
    h += "<button class=k id=bNext title='下一首'><svg width=17 height=17 viewBox='0 0 24 24' fill=currentColor><path d='M16 5h2v14h-2zM4 5v14l11-7z'/></svg></button>";
    h += "<button class=k id=bStop title='停止'><svg width=15 height=15 viewBox='0 0 24 24' fill=currentColor><rect x='6' y='6' width='12' height='12' rx='2'/></svg></button>";
    h += "</div><div class=prog><span id=tpos title='当前时间'>0:00</span><div class=track id=seek title='点击跳转'><i id=bar></i></div><span id=tdur title='总时长'>0:00</span></div></div>";
    h += "<div class=vol><button class=ibtn id=bLyric title='歌词'><svg width=16 height=16 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=1.8><path d='M4 5h16M4 10h16M4 15h10'/><circle cx='18' cy='17' r='2.5'/></svg></button>";
    h += "<button class=ibtn id=bChain title='信号链'><svg width=16 height=16 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=1.8><path d='M9 12a3 3 0 016 0'/><path d='M6 12H3M21 12h-3'/><circle cx=12 cy=12 r='3'/></svg></button>";
    h += "<span id=bpBadge title=''></span>";
    // 2026-10-26 F-4：有新版时的常驻徽标（用户要求「自动提示用户更新」）。
    //   放右簇而不是中间：不打断听歌；点击去「设置 → 诊断」的更新卡片。
    //   默认 display:none —— 没查到新版本时绝不占位（空 chip 会让人以为坏了）。
    h += "<span class='badge' id=updateBadge style='display:none;cursor:pointer' title=''></span>";
    h += "<span class=badge id=fmt>--</span><span class='badge g' id=gpub style='display:none'>GPU</span>";
    // 261024-02 #5：投放中的底栏徽标（与单曲页按钮、流媒体页推送区块同源 /api/cast/state）
    h += "<span class=badge id=castBadge style='display:none' title='正在投放'>UPnP</span>";
    h += "<svg width=14 height=14 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2 opacity=.55><path d='M3 10v4h4l5 4V6L7 10H3z'/><path d='M16.5 8.5a5 5 0 010 7'/></svg>";
    // 2026-10-25（音量曲线修复）：滑块改成**位置刻度** 0..1000（整数），
    // 由 JS 的 volPosToDb()/volDbToPos() 映射到 dB。原来 min=-60 max=0 是线性 dB 刻度，
    // 导致"拖到中间就没声音"（中点 -30 dB 只有 3% 振幅）。详见 ui_script.h 的曲线注释。
    h += "<input id=vol type=range min=0 max=1000 step=1 value=1000></div></div>";
    // ---------- 正在播放（点封面/曲名打开） ----------
    // 布局：CSS Grid 四行（2026-10-23 用户 261023-04 #6；1.1.4 加入第四行音频分析面板）——
    //   .nphero 封面+标题区 / .npbody（左歌词 + 右资料栏）/ #npAnal 音频分析 / .npctl2 进度控制区。
    //   任何尺寸下四行互不重叠：每行 min-height:0 + 行内滚动，控件不再绝对定位。
    h += "<div id=npPage>";
    h += "<div class=npbgwrap><div class=npbg id=npbg></div></div><div class=npveil></div>";
    // #5：页面最外圈刷成 --bg（暗角），与宿主 5px 边带同色 ⟹ 接缝不可见（见上方 CSS 注）
    h += "<div class=npedge></div>";
    // 2026-10-23 用户反馈「单曲播放页面无法拖动窗口（主页面可以）」：
    //   主页面的拖拽热区在顶栏，而 npPage 是 fixed 全屏覆盖层、把顶栏盖住 → 没有可拖区域。
    //   这里加一条覆盖层自己的拖拽条：透明、贴顶、高度 34px，鼠标按下时通过
    //   chrome.webview.postMessage("drag") 交给 launcher 的 WM_NCLBUTTONDOWN/HTCAPTION。
    h += "<div class=npgrip id=npGrip title='拖拽移动窗口'></div>";
    // 图标语义：双箭头指向中心 = 「缩小 / 退出全屏」，与 macOS 全屏窗口右上角一致。
    // 两条对角线，箭头尖都朝内：
    //   左上箭头：主线 (4,4)→(10,10)，箭头头从 (10,10) 向左、向上各一条
    //   右下箭头：主线 (20,20)→(14,14)，箭头头从 (14,14) 向右、向下各一条
    h += "<button class=npclose id=npClose title='返回（Esc）' aria-label='返回'>"
         "<svg width=18 height=18 viewBox='0 0 24 24' fill=none stroke=currentColor "
         "stroke-width=2 stroke-linecap=round stroke-linejoin=round>"
         "<path d='M4 4l6 6M10 10H5.5M10 10V5.5'/>"
         "<path d='M20 20l-6-6M14 14h4.5M14 14v4.5'/>"
         "</svg></button>";
    // 1.1.4-beta6（用户要求）：左「音频分析」/ 右「AI 资料」两侧竖栏可完全隐藏。
    // 两个圆形开关放在右上角返回键左侧；aria-pressed=true 表示面板正在显示（关闭态画斜杠）。
    // 状态存 localStorage（rta-np-anal / rta-np-rail），下次进单曲页沿用；点面板头部的同源隐藏键也写入同一状态。
    h += "<div class=nppanels role=group aria-label='单曲页侧栏开关'>";
    h += "<button class='nptoggle on' id=npAnalToggle aria-pressed=true aria-label='显示或隐藏音频分析面板' title='显示 / 隐藏音频分析面板'>"
         "<svg width=16 height=16 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2 stroke-linecap=round>"
         "<path d='M4 20V10M9.5 20V4M15 20v-7M20.5 20V7'/></svg></button>";
    h += "<button class='nptoggle on' id=npRailToggle aria-pressed=true aria-label='显示或隐藏 AI 资料面板' title='显示 / 隐藏 AI 资料面板'>"
         "<svg width=16 height=16 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2 stroke-linecap=round stroke-linejoin=round>"
         "<rect x='3.5' y='4.5' width='17' height='15' rx='3'/><path d='M7.5 9h9M7.5 12.5h9M7.5 16h5'/></svg></button>";
    h += "</div>";
    h += "<div class=npgrid id=npGrid>";
    // 行1：封面 + 标题区（标题/副题/元数据芯片/EQ 芯片）
    h += "<div class=nphero>";
    h += "<div class=npcover><img id=npCover alt=''></div>";
    h += "<div class=npinfo>";
    h += "<div class=npkind id=npKind>正在播放</div>";
    h += "<div class=nptitleline><div class=nptit id=npTitle>未播放</div>";
    h += "<button class=fav-btn id=npFavBtn title='收藏' style='padding:4px;display:none'><svg width=20 height=20 viewBox='0 0 24 24' fill=none stroke='currentColor' stroke-width=2><path d='M20.84 4.61a5.5 5.5 0 00-7.78 0L12 5.67l-1.06-1.06a5.5 5.5 0 00-7.78 7.78l1.06 1.06L12 21.23l7.78-7.78 1.06-1.06a5.5 5.5 0 000-7.78z'/></svg></button></div>";
    h += "<div class=npsub id=npSub></div>";
    h += "<div class=npnext id=npNextTrackHero style='display:none;font-size:12px;color:var(--mut2);margin-top:4px'></div>";
    // npMeta：元数据补全芯片（year/genre/albumArtist/已补全）+ 当前 EQ/IR 芯片，由 renderNp 填充
    h += "<div class=npmline id=npMeta></div>";
    h += "</div></div>";
    // 行2（1.1.4-beta4）：**左竖栏 音频分析 ┃ 中 歌词 ┃ 右竖栏 AI 整理**，三列等宽对称。
    //   左右栏显隐/长短都不影响中间歌词居中（.npbody 三列 1fr|2fr|1fr + 显式列定位）。
    //   右栏「AI 整理」：默认只露「歌曲 / 专辑 / 艺术家 / 作品」标签，点标签 → 右侧抽屉看内容。
    h += "<div class=npbody id=npBody>";
    // 左竖栏（col1）：音频分析面板。**永远可见**（默认 L0 三行摘要），卡片区内部纵向滚动，
    //   铺满行2 高度、绝不把播放控制挤出屏幕。内容与交互全部由 ui_script.h 的 ANL 状态机驱动：
    //   #npAnlStat = 状态文字（未播放 / 正在分析… / 缓存命中 / 分析失败·点击重试 / 分析于 HH:MM）
    //   #npAnlToggle = 三级折叠（0→1→2→0）；#npAnlRun = 手动强制重算（force=1）
    h += "<div class=npAnal id=npAnal>";
    h += "<div class=anlhead>";
    // 1.1.4-beta10：第 1 行只读（标题 + 状态），第 2 行才是操作 —— 与上面的 CSS 注释对应。
    h += "<div class=anlheadtop>";
    h += "<span class=anllab>音频分析</span>";
    h += "<span id=npAnlStat title='当前曲目的分析状态'>未播放</span>";
    h += "</div>";
    // 1.1.4-beta10 第 2 轮：三枚独立药丸 → 一个分段控件（一个外框、内部发丝分隔）。
    // 用 <b>：它是纯文字段而非"按钮造型"，观感与右栏的克制一致；点击行为完全不变。
    h += "<div class=anlacts><div class=\"npseg anlseg\">";
    h += "<b class=auto id=npAnlAuto title='播放时自动分析（每首只跑一次，切歌立即取消）' role=button tabindex=0 aria-pressed=false>自动</b>";
    h += "<b id=npAnlToggle title='切换详细程度：摘要 → 详细 → 全部指标' role=button tabindex=0 aria-label='切换详细程度'>详细</b>";
    h += "<b class=pri id=npAnlRun title='重新分析当前曲目（强制重算，忽略缓存）' role=button tabindex=0>分析</b>";
    h += "</div></div>";
    // 1.1.4-beta6：面板头部也能收起（与右上角开关同源状态），收起后完全隐藏。
    h += "<button class=anlhide id=npAnalHide title='隐藏音频分析面板，可在右上角重新显示' aria-label='隐藏音频分析面板'>"
         "<svg width=11 height=11 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2.4 stroke-linecap=round stroke-linejoin=round><path d='M14 6l-6 6 6 6'/></svg></button>";
    h += "</div>";
    h += "<div id=npAnlBody></div>";
    h += "</div>";
    // 中列（col2）：歌词，恒居中
    h += "<div class=nplyric2 id=npLyric><div class=npline>还没有在播放</div></div>";
    // 右竖栏（col3）：AI 整理。1.1.4-beta6：每个栏目一张小卡，卡内直接显示**精简的已整理资料**
    //   （优先 AI 缓存/自动整理出的字段，缺失时回落到本地曲库事实），不再只有一排空药丸。
    h += "<aside class=nprail id=npRail><div class=nprailcard>";
    h += "<div class=nprailhead><div class=nprailcap>AI 整理</div>";
    h += "<div class=\"npseg railseg\" id=npRailSeg role=group aria-label='AI 整理详细程度'>";
    h += "<b id=npRailBrief class=on role=button tabindex=0 aria-pressed=true title='简略：每栏两行摘要'>简略</b>";
    h += "<b id=npRailDetail role=button tabindex=0 aria-pressed=false title='详细：多行简介与更多字段'>详细</b>";
    h += "</div>";
    h += "<button class=nprailhide id=npRailHide title='隐藏 AI 资料面板，可在右上角重新显示' aria-label='隐藏 AI 资料面板'>"
         "<svg width=11 height=11 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2.4 stroke-linecap=round stroke-linejoin=round><path d='M10 6l6 6-6 6'/></svg></button>";
    h += "</div>";
    h += "<div class=npchipwrap id=npTabs data-detail=0></div>";
    // 261024-04 #7：自动加载的状态/失败重试行（正常态 display:none，不打扰版面）
    h += "<div id=npSummHint class=nprailhint style='display:none'></div></div></aside>";
    h += "</div>";
    // 行4：控制区（整页也要能操作，否则进来就必须退出）
    h += "<div class=npctl2>";
    h += "<div class=npseek id=npSeek title='点击跳转'><i id=npBar></i></div>";
    // 261024-01 #3b ①：音量不再单独一行 —— 「时间 / 控制键 / 音量」同处一行（三列网格，中列恒居中）。
    h += "<div class=npctlrow>";
    h += "<div class=nptime><span class=tval id=npPos>0:00</span><span class=tsep id=npSep>/</span><span class=tval id=npDur>0:00</span></div>";
    h += "<div class=npkeys>";
    // 左组：循环方式 + 上一首。循环按钮直接把 #sRep 的值改掉并下发（唯一真相源，
    // 见 ui_script 的 cycleRep()——整页与底栏/设置页共用同一个值，不各存一份）。
    h += "<div class='grp l'>";
    h += "<button class=k id=npRep title='循环方式'><svg width='18' height='18' viewBox='0 0 24 24' fill=none stroke='currentColor' stroke-width='2'>";
    h += "<path d='M4 9V7a2 2 0 012-2h11'/><path d='M14 2.5L17.5 5 14 7.5'/><path d='M20 15v2a2 2 0 01-2 2H7'/><path d='M10 21.5L6.5 19 10 16.5'/></svg>";
    h += "<span id=npRepOne style='position:absolute;font-size:10px;font-weight:700;display:none;margin-top:-18px;margin-left:22px'>1</span></button>";
    h += "<button class=k id=npPrev title='上一首'><svg width='18' height='18' viewBox='0 0 24 24' fill='currentColor'><path d='M6 5h2v14H6zM20 5v14l-11-7z'/></svg></button>";
    h += "</div>";
    h += "<button class='k big' id=npPlay title='暂停 / 继续'><svg width='16' height='16' viewBox='0 0 24 24' fill='currentColor'><path id='npIcP' d='M7 5h4v14H7zM13 5h4v14h-4z'/></svg></button>";
    h += "<div class='grp r'>";
    h += "<button class=k id=npNext title='下一首'><svg width='18' height='18' viewBox='0 0 24 24' fill='currentColor'><path d='M16 5h2v14h-2zM4 5v14l11-7z'/></svg></button>";
    h += "<button class=k id=npStop title='停止'><svg width='15' height='15' viewBox='0 0 24 24' fill='currentColor'><rect x='6' y='6' width='12' height='12' rx='2'/></svg></button>";
    h += "</div>";   // .grp.r
    h += "</div>";   // .npkeys —— 音量必须和 npkeys 同级，才是"同一行"
    // 音量并入同一控制行（#3b ①）；滑块本身是 #vol 的镜像（同一个 S.vol 真相源，见 setVol）
    h += "<div class=npvol><svg width='14' height='14' viewBox='0 0 24 24' fill=none stroke='currentColor' stroke-width='2' opacity=.6><path d='M3 10v4h4l5 4V6L7 10H3z'/><path d='M16.5 8.5a5 5 0 010 7'/></svg>";
    // 同上：位置刻度 0..1000，由 JS 曲线换算成 dB
    h += "<input id=npVol type=range min=0 max=1000 step=1 value=1000 title='音量（dB）'>";
    h += "<span class=vlab id=npVolLab>0.0 dB</span></div>";
    h += "</div>";   // .npctlrow
    h += "</div>";   // .npctl2
    // 关：.npgrid → #npPage
    h += "</div>";
    // 资料浮层（#3b ③）：默认隐藏；点右侧栏目卡才滑出。层级在 .npgrid 之上、#modal 之下。
    h += "<div class=npdrawerbg id=npDrawerBg></div>";
    // 1.1.4-beta6：外再套一层剪裁容器 —— 收起时浮层停在画布右侧之外，若不剪裁会撑大
    // #npPage 的 scrollWidth（审计实测 1576 视口下 scrollWidth=2045，属"看不见的横向溢出"）。
    // 剪裁层自身不吃事件（pointer-events:none），浮层本体单独恢复 pointer-events:auto。
    h += "<div class=npdrawerclip>";
    h += "<aside class=npdrawer id=npDrawer>";
    h += "<div class=npdhead><span class=npdkicker id=npDrawerKind>资料</span>";
    h += "<div class=npdname id=npDrawerName></div>";
    h += "<span class=npdstat id=npDataStat></span>";
    h += "<button class=npdclose id=npDataClose title='关闭（Esc）'><svg width=14 height=14 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2><path d='M18 6L6 18M6 6l12 12'/></svg></button>";
    h += "</div><div class=npdbody id=npDataBody></div></aside>";
    h += "</div>";
    h += "</div>";

    h += "<div id=modal><div class=mcard><div class=mhead><b id=mtitle>信号链</b><span class=sp></span><button class=ibtn id=mclose><svg width=15 height=15 viewBox='0 0 24 24' fill=none stroke=currentColor stroke-width=2><path d='M18 6L6 18M6 6l12 12'/></svg></button></div><div class=mbody id=mbody></div></div></div>";
    h += "<div class=toast id=toast></div></div>";
    // 1.1.4-beta10：页面内自检的服务端触发开关。
    // 为什么还留着服务端标志：旧侧栏通道会丢掉 ?selftest=1（页面读不到，表现成"点了没反应"）；
    // ego 通道下 URL 参数可用，但标志文件保证**任何**一次页面加载都带开关、且只跑一次，
    // 与宿主怎么改写 URL 无关。
    if (selftest_flag_present()) h += "<script>window.__SELFTEST_AUTO=1;</script>";
    h += "<script src=/app.js></script>";
    h += rta_i18n_body_script();
    h += "</body></html>";
    return h;
}

} // namespace rta::net
