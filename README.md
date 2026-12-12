# ChronoShift

[下载 Windows x64 版](https://github.com/cikezhu/ChronoShift/releases/latest) · GPL-3.0

为一个进程伪造系统时间与文件时间。目标程序看到的是设定的日期，系统时钟不受影响，磁盘上文件的真实时间戳也不会被改写。

用于打开过期许可的旧工程、复现特定日期下的构建结果，或在测试中固定时间。

## 特性

- **只影响目标进程**：时间偏移在进程内生效，系统时钟和其他程序不受干扰。
- **文件时间同步偏移**：目标程序读到的文件创建/修改/访问时间同样落在虚拟日期上，不写回磁盘。
- **两种时间模式**：固定时刻，或从设定时刻开始正常走动。
- **配置即入口**：一条配置保存后生成桌面快捷方式，并可为它绑定文件类型，双击文件直接用这套虚拟时间打开。
- **原样保留图标与预览**：绑定后的文件在资源管理器中仍显示原程序的图标，缩略图预览也保持原样。
- **32/64 位自适应**：启动器按目标 PE 的位数自动调用对应组件。

## 工作原理

### 注入

启动器以挂起方式创建目标进程，在它的地址空间里通过远程线程加载 `chronoshift_hook64.dll`（或 32 位版本），注入完成后恢复主线程。参数、工作目录、环境变量都由启动器设置，目标程序对此无感知。

### 时间来源

Hook 模块对目标程序的导入表打补丁，同时用内联钩子覆盖那些绕过导入表的调用，所以无论程序是直接调用、还是通过 `GetProcAddress` 或 ntdll 取函数地址，拿到的都是偏移后的时间：

| 类别 | 覆盖的接口 |
|---|---|
| 系统时间 | `GetSystemTime`、`GetLocalTime`、`GetSystemTimePreciseAsFileTime`、`GetSystemTimeAsFileTime` |
| 高精度计数 | `QueryPerformanceCounter`、`NtQuerySystemInformation` |
| 文件时间 | `GetFileTime`、`GetFileAttributesEx`、`NtQueryInformationFile` |

时间偏移是一个固定差值（虚拟时刻减真实时刻）。开启“时间继续走动”时偏移量保持不变，虚拟时间随真实时间推进；关闭时目标程序始终看到同一时刻。“虚拟化计时器”进一步把 `GetTickCount` 系列也纳入换算，默认关闭，因为它会改变超时与动画的语义。

### 文件关联与图标

文件关联不是把 ProgID 直接指向启动器。资源管理器在缩略图右下角画的那个小角标，取的是**打开该文件的程序自身**的图标，与 ProgID 的 `DefaultIcon` 无关。因此每条“程序 + 后缀”组合都会在程序目录生成一个启动器副本，例如 `ChronoShift-Rhino-3dm.exe`，把该后缀对应程序的图标嵌入其中，打开命令指向这个副本。

图标来源以配置里选定的程序为准：该程序为这个后缀专门声明过图标就用它，没有就用程序本身的图标，不会改成其他程序的图标。需要手工指定时可用 `/icon-source`。

### 配置与入口

配置存放在 `%APPDATA%\ChronoShift\Profiles\<程序>-<日期>.ini`，包含启动设置、绑定的文件类型和它拥有的快捷方式路径。保存一条配置会依次完成：写配置文件、创建或更新桌面快捷方式、同步文件关联、刷新图标缓存。

一个文件类型只属于一条配置。改绑时如果该类型已被别的配置占用，保存会被拒绝并指出占用者。

## 使用

1. 打开 `ChronoShift.exe`，选择目标程序（可拖入 exe），设定虚拟日期与时刻。
2. 需要的话填入启动参数、工作目录，或勾选“以管理员身份运行”。
3. 点 **保存**。首次保存会生成桌面快捷方式；在“文件类型”里加上后缀，双击这类文件就会用这套虚拟时间打开。
4. 之后日常使用直接用快捷方式或双击文件，不需要再打开这个窗口。

改动未保存就关闭窗口时会先询问。`Ctrl+S` 保存。

详细的操作说明见 [docs/USAGE.md](docs/USAGE.md)。

## 命令行

```
ChronoShift.exe /profile <配置.ini> [文件...]      用指定配置启动
ChronoShift.exe /sync-assoc <配置.ini>             按配置登记文件关联
ChronoShift.exe /remove-assoc <配置.ini>           解除该配置的文件关联
ChronoShift.exe /make-shortcut <配置.ini>          创建或更新桌面快捷方式
ChronoShift.exe /remove-shortcut <配置.ini>        删除该快捷方式
ChronoShift.exe /icon-source <.后缀> <"exe",序号>  指定某后缀的图标来源
ChronoShift.exe /icon-source <.后缀> -             恢复按程序自动判断
ChronoShift.exe /fix-icons                         重建资源管理器图标缓存
ChronoShift.exe /fix-icons <目录>                  只重建该目录内文件的缩略图
```

## 构建

需要 Windows、CMake 3.20+ 与支持 C++20 的编译器（MSVC 或 MinGW-w64），以及 Ninja。

```bat
cmake -S . -B build64 -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build64
ctest --test-dir build64 --output-on-failure
```

32 位组件需要另行构建，并在配置时指定 32 位编译器：

```bat
cmake -S . -B build32 -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=i686-w64-mingw32-g++
cmake --build build32
```

产物为 `ChronoShift.exe`、`ChronoShift32.exe` 与两个 Hook DLL，四者必须放在同一目录。发布包用脚本打包，文件清单写死在脚本里：

```bat
python tools/package.py
```

`ChronoShift-<程序>-<后缀>.exe` 是登记时现场生成的图标副本，属于运行时产物，不进发布包（`tools/package.py` 只按白名单收集文件）。

## 目录结构

```
src/
  launcher.cpp        启动器：配置台界面、注入、关联、快捷方式、图标
  iat_hooks.cpp       时间与文件时间的拦截实现
  hook_exports.cpp    Hook DLL 的导出入口
  version.rc          版本资源与应用图标
include/chronoshift/  时间换算的公共定义
tests/                单元测试与验证工具
third_party/minhook/  内联钩子库
docs/                 操作说明
```

## 已知限制

- 仅支持 Windows。
- 目标程序若带 `requireAdministrator` 清单，需要通过快捷方式以管理员身份启动；双击文件启动的实例无法提权。
- 通过文件关联或拖放启动时，进程由资源管理器创建，同样不提权。
- 极少数程序使用自己的时间源（如直接读取硬件时钟或自带的加密计时器），注入后不生效。
- 系统“始终使用此应用打开”的选择受 Windows 保护，程序不能代为写入；登记后需要在系统弹出的对话框里确认一次。

## 许可证

GPL-3.0，见 [LICENSE](LICENSE)。内置的 MinHook 按其 BSD 2-Clause 许可分发，见 `third_party/minhook/LICENSE.txt`。
