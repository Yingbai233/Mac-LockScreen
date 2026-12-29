# Mac-LockScreen

简体中文 | [English](#english)

## 软件介绍
- Mac-LockScreen是一款适用于Windows10/11的MacOS样式锁屏替换软件

## 特点
- MacOS样式液态玻璃时钟界面
- 支持使用WallpaperEngine的动态壁纸
- 包体体积小,安装使用便捷
  
## 使用 方式

- 双击 `MacLockScreenSetting.exe` 打开设置，可调整锁屏样式、壁纸、字体、语言等。
- 按 `Win + L` 锁定电脑查看效果；锁屏时按 `Esc` 返回 Windows 原生登录界面。
- 在设置「关于 → 软件服务」中点击「启动服务」或「关闭服务」，启用或停用 Mac-LockScreen 锁屏。
- 外观配置保存在根目录 `config.ini`

## 安装方式

- 免安装：从 GitHub Releases 下载 `Mac-LockScreen-v1.0.1-win-x64.zip`，解压到固定目录。
- 双击 `MacLockScreenSetting.exe`，进入「关于 → 软件服务」，点击「启动服务」并允许管理员权限，即可完成启用，无需运行安装脚本。
- 需要移动目录时，先关闭服务，移动后再启动服务。
- 卸载时先关闭服务，再删除整个文件夹即可。

## 运行方式

- 系统要求：64 位 Windows 10 / 11。
- 设置程序为 `MacLockScreenSetting.exe`；守护服务会按需启动锁屏宿主 `MacLockScreen.exe`。
- 解锁密码由 Windows 原生校验，本软件不保存密码。
- 若需紧急恢复 Windows 原生锁屏，请以管理员身份运行 `scripts\restore-native.bat`,或在设置里关闭服务。

## 声明

* 修改 Windows 登录界面存在一定系统风险，请自行评估；

* 使用本项目即表示你了解并自行承担相关风险。

* 本项目与Apple（苹果）公司无任何关联

## 使用项目

- [0kzh/glisse](https://github.com/0kzh/glisse)（MIT）：液态玻璃控件参考与实验性集成。
- [SeaSinvo/PhigrOSLock](https://github.com/SeaSinvo/PhigrOSLock)（MIT）：设计思路和实现方式基础
- [zagnut531/macOS-26-Icons](https://github.com/zagnut531/macOS-26-Icons)：设置侧栏图标素材。

## English

### Overview

- Mac-LockScreen is a macOS-style lock screen replacement for Windows 10/11.

### Features

- macOS-style liquid glass clock interface
- Supports dynamic wallpapers from Wallpaper Engine
- Small package size, easy to install and use

### Usage

- Double-click `MacLockScreenSetting.exe` to open Settings, where you can customize the lock screen style, wallpaper, fonts, language, and more.
- Press `Win + L` to lock your PC and see the result. While the lock screen is showing, press `Esc` to return to the native Windows sign-in screen.
- In Settings, go to **About → Software Service** and click **Start Service** or **Stop Service** to enable or disable the Mac-LockScreen lock screen.
- Appearance settings are stored in `config.ini` in the root directory.

### Installation

- Portable: Download `Mac-LockScreen-v1.0.1-win-x64.zip` from GitHub Releases and extract it to a permanent folder.
- Double-click `MacLockScreenSetting.exe`, go to **About → Software Service**, click **Start Service**, and allow administrator privileges. No installation script is required.
- To move the folder, stop the service first, move the folder, and then start the service again.
- To uninstall, stop the service first, then delete the entire folder.

### How It Runs

- System requirements: 64-bit Windows 10 or 11.
- The settings app is `MacLockScreenSetting.exe`. The guard service starts the lock-screen host `MacLockScreen.exe` on demand.
- Unlock passwords are verified natively by Windows. This software does not store passwords.
- To urgently restore the native Windows lock screen, run `scripts\restore-native.bat` as administrator, or turn off the service in Settings.

### Disclaimer

- Modifying the Windows sign-in interface involves certain system risks; please assess them at your own discretion.
- By using this project, you acknowledge and accept the associated risks yourself.
- This project is not affiliated with Apple Inc. in any way.

### Projects Used

- [0kzh/glisse](https://github.com/0kzh/glisse) (MIT): Reference for liquid glass controls and experimental integration.
- [SeaSinvo/PhigrOSLock](https://github.com/SeaSinvo/PhigrOSLock) (MIT): Foundational design ideas and implementation approach.
- [zagnut531/macOS-26-Icons](https://github.com/zagnut531/macOS-26-Icons): Icon assets for the settings sidebar.

## 开发记录

### 修复：首次开机静态阶段液态玻璃取色错误（2026-12-28 20:13）

- 首次开机时宿主以静态模式展示动态壁纸的原生分辨率快照，此时视频 / Scene 后端尚未启动。时钟、日期和密码框的玻璃烘焙却因后端为空重新解析壁纸，读到了 Wallpaper Engine 的方形封面图，而不是屏幕上实际显示的宽屏快照，导致折射内容和自动明暗判断取色错位，看起来像玻璃效果丢失。
- `src/host/host_window.cpp` 的 `BakeGlassSurface` 与 `BuildDateGlass` 现在优先从 `bgStillSource`（当前实际绘制的静帧）采样；没有可读帧时才保留原有回退。动态帧正常播放时仍直接读取实时帧，玻璃公式与配置未改。
- 仅重新编译部署宿主；备份 `build/host_window_before_boot_glass_source.cpp`，脚本 `build/deploy_boot_glass.ps1`，结果 `build/boot_glass.result`（exit=0）、`build/boot_glass.service`（Running）。首次开机的实机重启效果尚未复测。

## 锁屏样式预览

设置程序的「锁屏样式」页顶部提供只读实时预览，使用与锁屏相同的渲染逻辑和当前壁纸静态高清图，修改样式参数后即时更新。预览显示真实的日期、时钟、头像、用户名、密码框与电源按钮；预览窗与参数区一起滚动，参数行保持正常间距。双击可全屏预览，按 Esc 返回。开发版设置与分发版设置均支持该预览。
