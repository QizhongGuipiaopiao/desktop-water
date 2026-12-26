# DesktopWater 桌面粒子水

<img src="assets/icon.png" width="128" alt="DesktopWater 图标">

在 Windows 桌面上养一汪真实的水。DesktopWater 是一个全屏透明覆盖层程序：GPU 上的
SPH（光滑粒子流体动力学）模拟上万颗水粒子，metaball 等值面重建出连续水面，配合屏幕
折射、环境反射与沸腾气泡，让水看起来真的"躺"在你的桌面上。左侧参数面板与右上角工具箱
全部自绘，点击 UI 不会穿透到桌面，其余区域照常操作。

## 功能特性

- **GPU SPH 流体**：Vulkan compute 管线，密度/压力/粘度/重力全部在 GPU 上积分，
  粒子上限 1 万~100 万可调（水量随上限增长）+ 预留发射槽，5 次子步保证稳定。
- **metaball 水面**：半分辨率高斯场 + 等值面提取，水面连续圆润，细水流也不会断成珠。
- **透明折射**：采样真实桌面壁纸做折射与 Beer-Lambert 吸收，水色/透明度/折射率可调。
- **环境反射**：反射天空壁纸与摄像头画面（Media Foundation 采集），水面会映出周围环境。
- **温度与沸腾**：读取 CPU 温度（WMI）驱动水温，高温时产生气泡与沸腾效果，气泡量可调。
- **左侧参数面板**：浓稠度、透明度、折射、反光、气泡量、温度、粒子上限（1 万~100 万）
  7 条滑条，实时生效。
- **窗口流水**：面板与工具箱右下角各有一个"流水"开关（默认开启），开启时沿窗口底边
  整行向下流出一排水帘，落入桌面水面；循环用水，不会流干。水流经之处屏幕会像雨天
  窗户一样沾上水珠：水珠折射背后桌面，大水珠缓缓下滑并留下淡淡湿痕，最后汇入水面。
- **右上角工具箱**：
  - 5 类对象：出水口、吸水口、半开管道（只接水运水，不自己喷水）、方块、球体；
  - 点击放置、选中拖拽、删除、清空；每类对象自带流量/流速/半径等滑条；
  - 刚体三态模式：可动 / 固定 / 旋转，取色器自定义颜色；
  - 球体表面细分 1~5 级可调；
  - 软管：按住拖拽即可朝任意方向喷出一股层流水柱。
- **OBJ 导入**：导入任意 OBJ 模型作为刚体浮在水上（附示例 `rect_test.obj`），
  支持粗糙度与透明度调节，浮力按局部水量计算。
- **柔和注水**：启动后 20 秒内缓慢注满，不会一开场就水花四溅。
- **状态持久化**：设置、对象、导入模型与水面快照每 8 秒自动保存到 exe 旁的
  `DesktopWater.state`，退出时再存一次，下次打开原样恢复。
- **层流水柱**：出水口/软管按静止间距相位连续发射，速度零抖动，水流聚束不喷溅。

## 安装

不想自己编译？到 [Releases](https://github.com/QizhongGuipiaopiao/desktop-water/releases)
下载 `DesktopWater-Setup-1.1.0.exe` 双击安装：无需管理员权限（装在当前用户目录），
可选创建桌面快捷方式与开机自启，卸载走系统“应用和功能”。安装包也可自行编译：
装好 [Inno Setup 6](https://jrsoftware.org/isinfo.php) 后先跑 `build.bat`，再跑
`ISCC installer\DesktopWater.iss`，产物在 `installer\Output\`。

## 环境要求

| 依赖 | 说明 |
| --- | --- |
| Windows 10/11 x64 | 需要桌面窗口管理器合成 |
| 显卡驱动 | 支持 Vulkan 1.2+ |
| Visual Studio 2022 | C++ 桌面开发工作负载（或 Build Tools）+ Windows SDK |
| [Vulkan SDK](https://vulkan.lunarg.com/sdk/home) | 需要其中的 `glslc` 着色器编译器 |

## 构建

```bat
git clone https://github.com/QizhongGuipiaopiao/desktop-water.git
cd desktop-water
build.bat
```

`build.bat` 会自动定位 MSVC（vswhere 优先，其次常见安装目录）与 Vulkan SDK
（`VULKAN_SDK` 环境变量优先，其次 `C:\VulkanSDK` 下最新版本），编译全部着色器与
主程序，产物为 `build\DesktopWater.exe`。应用图标缺失时会由 `tools\make_icon.ps1`
自动生成（纯 System.Drawing 脚本，无第三方依赖）。

## 使用

| 操作 | 说明 |
| --- | --- |
| `Ctrl+Shift+P` | 显示/隐藏左侧参数面板 |
| `Ctrl+Shift+T` | 显示/隐藏右上角工具箱 |
| `Ctrl+Shift+Q` | 退出 |
| 托盘图标右键 | 退出 |
| 工具箱选中类型后点击桌面 | 放置对象；点击已有对象则选中/拖拽 |
| 按住软管拖拽 | 朝拖拽方向喷水 |
| 面板/工具箱滑条 | 实时调节水与对象参数 |

退出或每 8 秒自动保存状态到 exe 同目录的 `DesktopWater.state`；删除该文件即可
恢复"第一次启动"。分辨率变化时对象位置自动收敛回屏幕内。

## 项目结构

```
├─ build.bat              一键构建（自动探测 MSVC / Vulkan SDK）
├─ installer/DesktopWater.iss  Inno Setup 安装包脚本（产物在 installer/Output/）
├─ src/
│  ├─ main.cpp            Win32 覆盖层、Vulkan 初始化、GDI+ 面板与工具箱、持久化
│  ├─ model.h             刚体网格（盒/球/OBJ）、浮力与水中裁剪、环境反射绘制
│  ├─ objects.h           世界对象（出水口/吸水口/管道）与刚体管理
│  ├─ app.rc / app.ico    图标与版本资源
│  └─ shaders/
│     ├─ sph_grid.comp    空间哈希网格 + 柔和注水发射
│     ├─ sph_density.comp 密度/压力计算
│     ├─ sph_force.comp   压力/粘度/重力/对象交互/槽壁约束 + 积分
│     ├─ spawn.comp       出水口/软管层流发射队列
│     ├─ field.vert/frag  metaball 高斯场（半分辨率）
│     ├─ water.vert/frag  等值面水面：折射、吸收、反射、泡沫
│     ├─ particle.*       粒子调试视图
│     └─ bubbles.comp / bubble.*  沸腾气泡生成与绘制
├─ tools/make_icon.ps1    图标生成脚本（绘制水滴 + 打包多尺寸 ICO）
├─ assets/icon.png        图标原图
└─ rect_test.obj/.mtl     OBJ 导入示例
```

## 技术要点

- WCSPH：状态方程压力 + 人工粘度，核半径 10px，静止间距 4px，重力 1500px/s²。
- 渲染链：桌面壁纸 → 折射采样 → metaball 场 → 等值面着色 → GDI+ UI 合成 →
  `UpdateLayeredWindow` 逐像素 alpha 覆盖层。
- 层流发射：发射速率 = 流速/静止间距，沿流向按相位铺粒子，杜绝过密发射导致的压力炸开。
- 半开管道：GPU 侧单侧壁面约束（底板 + 封闭进水端），顶部与出水端敞开，只运输不喷水。
- 摄像头会捕捉环境，并在物体上形成反射的影子
## 许可证

[MIT](LICENSE)
