# 交接文档 — CjBridge（Skyrim SE × AssaultCube 像素桥）

> 写于 2026-12-10 18:00。给下一个会话里的自己：先读完这一页，再动手。
> 项目根：`D:\Janimemod\CjBridge`。目标不是"把 CS 塞进 Skyrim"，而是**两个游戏共享一个画面**：
> Skyrim 提供世界/光照/NPC/UI，客端提供**第一人称手、武器、动画、枪口火焰、弹道**。

---

## 1. 现在能做什么（已验证）

- 客端 **AssaultCube** 无窗口运行（`SDL_WINDOW_HIDDEN`），渲染到自己的 **RGBA8 FBO**（1280×800）
- 每帧导出颜色到共享内存 `Local\CJBRIDGE_v1`（30 Hz 限流），宿主**用 alpha 通道合成**（不再色键抠像）
- 宿主 SKSE 插件在 `MenuManagerDrawInterfaceStart`（REL `82084`）里、**UI 之前**合成客端画面
- 输入：宿主低层钩子 → 共享内存 → 客端消费
  - 左键开火（客端播放动画 + 宿主射线判定伤害）
  - 右键开镜（仅狙击）
  - 滚轮循环武器、**数字键 1~9 直接选槽**、R 换弹标志
- 伤害：按 AC 原表（`source/src/server.h:523 guninfo guns[]`）分武器伤害/射速/弹丸/射程
  - 非致命 → `Actor::DoDamage`（有敌意/赏金）
  - 致命 → `ActorValue` 直扣（`DoDamage` 在致命一击时会崩，已实测）
- 宿主自绘：**准星、命中火花、子弹轨迹、枪口火焰贴图**（AC 原版贴图 → 32bpp BMP，黑底已烘进 alpha；见 §6.11）
- 客端相机**完全冻结**（不跟随宿主角度，只画正前方的手+枪）
- 客端 HUD 已关闭；客端世界被洋红/透明覆盖，只有武器层参与合成
- 客端视觉：武器贴图正常（视图模型强制满亮）、枪身回弹动画保留、**视角不上抬**
- 客端地图：加载后把出生点周围 96 格 `type=SPACE`，玩家坐标固定在地图中心

## 2. 已知问题

| 问题 | 现状 | 线索 |
|---|---|---|
瞄准漂移 | **已解决（2026-12-10 19:02）** | 根因是**我们自己的低层钩子**：`WH_MOUSE_LL/KB_LL` 装在渲染线程上，且回调里每次都调 `RE::UI` 单例 → 每个鼠标事件排在渲染后面、还随时可能超时降级。改为独立线程 + 钩子内只读 `std::atomic<bool>` 后实测不飘。旧结论"msedge warp 光标"已证伪（Skyrim 走原始输入） |
帧率 | 2560×1600 时客端只有 24 fps（16.4 MB/帧）；1280×800 明显更好 | 延迟来自 `glReadPixels` 同步阻塞 + 上传拷贝 |
共享纹理 | **本机 interop 全 PASS，但跨位数不可用** | 客端 32 位、宿主 64 位，D3D11 `OpenSharedResource1` 不支持跨位数。唯一出路：客端编 64 位 |
墙体遮挡 | 未实现 | `TES::Pick()` 需要完整初始化的 `bhkPickData`（collector/filter），裸调用会崩。参考 SkyDoom `ResolveSkyDoomHitPipeline` |
客端 HUD | 已关闭（用户要求） | `rendergl.cpp` 里 `if (false) gl_drawhud(...)` |
准星 | 宿主自绘，`g_showCross` 控制 | `skyrim\crosshair.h` |
火焰贴图 | 黑底已 keying 进 alpha（`A=luminance`），32bpp 走 premultiplied-over；24bpp 素材仍走旧加法 | `skyrim\flashfx.h`、原件 `flash.orig24.bmp` |

## 3. 目录与文件

```
D:\Janimemod\CjBridge\
  skyrim\                宿主（SKSE 插件，x64，CommonLibSSE-NG 10.1.0）
    plugin.cpp           相机发布、合成、输入、伤害、自绘（火花/轨迹/火焰）
    crosshair.h          屏幕空间四边形着色器（准星 + 火花/轨迹复用）
    flashfx.h            枪口火焰贴图（黑底加法混合）
    gunrender.h          早期"宿主自绘 CS 枪"，现已不用
    skinsys.h / viewmodel*.h  早期网格注入路径，现已不用
  docs\
    PLAN.md              原始方案（像素桥 + 双向联动 + 无窗口 + 8 阶段判据）
    CONTRACT.md          契约：所有权/单位/通道/生命周期
    DEVLOG.md            按阶段记录的踩坑史（很值钱）
    STATUS.md            状态快照 + 未解决问题
    HANDOFF.md           本文件
  backup\
    2026-12-10_1450_lowlat\   低延迟版（含源码 + exe + dll + 恢复说明）
    2026-12-10_1525_good\     可玩版快照
    2026-12-10_1330\          更早的稳定快照
  tools\
    cursor_probe.exe     光标位移统计（漂移量化）
    cursor_watch.exe     追踪"谁在动光标"（打印前台进程名 + 裁剪矩形）
    probe_interop.exe    WGL_NV_DX_interop2 可行性探针（本机全 PASS）
    watch_now.cmd        后台跑 60 秒追踪 → watch.log
    rawinput_probe.exe   原始输入统计（按设备名列 delta）。**只能单独跑，不要往游戏进程里注册**
    rawinput_probe.cpp   上面那个的源码（cl 编译，见 build_probe.bat）
  launch_v2.cmd          启动器：隐藏客端 → 起 Skyrim → 退出时杀客端
  guest\guest_dxinterop.h 客端共享纹理封装（已写，当前未启用）

D:\Janimemod\_ref\ac\AC-master\       客端源码（我们改过的）
D:\Janimemod\ac\                      客端运行目录（ac_client.exe + packages）
D:\Janimemod\ac_vanilla\              原版对照（未打补丁，用于二分定位）
D:\Janimemod\CjBridge\build\Release\CjBridge.dll   宿主产物
```

## 4. 构建 / 部署（每次改完都要做）

**宿主**（x64，CMake）：

```powershell
cd D:\Janimemod\CjBridge
cmake --build build --config Release
Copy-Item build\Release\CjBridge.dll "D:\SteamLibrary\steamapps\common\Skyrim Special Edition\Data\SKSE\Plugins\CjBridge.dll" -Force
```

**客端**（Win32，MSBuild，必须指定 v143）：

```powershell
$sln="D:\Janimemod\_ref\ac\AC-master\source\vcpp\assaultcube.sln"
& "C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe" $sln /p:Configuration=Release /p:Platform=Win32 /p:PlatformToolset=v143 /m
Copy-Item D:\Janimemod\_ref\ac\AC-master\bin_win32\ac_client.exe D:\Janimemod\ac\ac_client.exe -Force
```

> 改分辨率必须**两边同时改**：客端 `CJB_W/CJB_H`（main.cpp）+ 宿主 `BRIDGE_W/BRIDGE_H`（plugin.cpp）。

## 5. 客端改动清单（改了哪些文件、为什么）

| 文件 | 改动 |
|---|---|
`main.cpp` | 无窗口创建（`SDL_WINDOW_HIDDEN`，`CJB_SHOWWINDOW` 可临时显示）；共享内存导出（30 Hz）；`CjbApplyInput` 消费 pad；`CjbApplyCamera` **冻结视角**；固定玩家在中心；`inputgrab()` 直接 return；`resetmousemotion()` 不 warp；`checkmousemotion()` 不读鼠标；guns recoil 清零但保留 `mdl_kick_*` |
`rendergl.cpp` | 帧内顺序：世界渲染（只为加载贴图）→ 清屏透明 → 手雷 → 子弹轨迹 → 武器 → 开镜遮罩 → 导出；HUD 关闭。**枪口火焰粒子没有关闭**（1217 行的 `PT_HUDFLASH` 一直在画），改的是贴图：`muzzleflash.png` 带 alpha |
`rendermodel.cpp` | 视图模型（`ANIM_DYNALLOC`）强制满亮，解决"枪纯黑" |
`renderparticles.cpp` | 202 行火焰贴图 `muzzleflash.jpg` → `muzzleflash.png`（去黑底）；`PT_HUDFLASH` 的 `GL_ONE, GL_ONE_MINUS_SRC_COLOR` **不分离 alpha**，贴图没 alpha 时会把整块四边形写成不透明黑——这就是"黑底方块" |
`world.cpp` | 未修改（曾试过整图铲平，导致渲染循环不启动，已回滚） |
`guest_dxinterop.h` | 共享纹理封装，当前**未启用**（跨位数不可用） |

## 6. 关键"不要再踩"的坑

1. **不要用字符串匹配当"改动已生效"** —— 本会话因此误报过 4 次。改完必须 grep 编译产物或看运行日志。
2. **不要按行号盲改大括号密集的代码**（main()/gl_drawframe），造成过多次文件损坏。优先 `edit` 工具按唯一文本替换，或整段重写。
3. **低层鼠标钩子里不要做重活**（遍历 Actor、改血量）。Windows 会因为回调超时**静默摘掉钩子**，表现为"玩一会儿就失灵"。
4. **不要在后台线程碰引擎对象**（`GetAngleZ`、`CullNode`、DoDamage）。会和渲染线程竞争 → 随机崩溃。相机发布已改到 `HookUIStart`（游戏线程）。
5. **致命一击不要用 `DoDamage`**（会重入死亡/AI 代码崩溃）。
6. **色键抠像必然留粉边**：模型边缘抗锯齿是混色。正解是 alpha 通道（客端 FBO + 透明清屏）。
7. **窗口帧缓冲没有 alpha**：清成透明也会被读成不透明 → 必须渲染到自己的 RGBA8 FBO。
8. **加法混合的黑底不是黑色方块问题**：黑底=0 贡献，天然透明；出现方块说明还有别的东西在画（这次是客端自己的火焰粒子）。
9. **`pad` 通道语义**：`pad[1]`=按键位、`pad[2]`=客端→宿主 当前武器槽、`pad[3]`=滚轮上下计数、`pad[4]`=共享纹理句柄（未启用）、`pad[5]`=宿主→客端 选枪请求。
10. **火焰贴图的"黑底"必须烘进 alpha，且 alpha 要跟颜色线性同步**：24bpp 的 alpha 恒为 255，一旦换个混合模式黑底立刻现形；`a = L` 才自洽，写成硬阈值（`smoothstep(L,6,56)`）会在 over 混合下啃出一圈暗环。32bpp BMP 要写 **BITMAPV4HEADER + BI_BITFIELDS**，写 BI_RGB 时 GDI+ 会把 alpha 丢掉。
11. **实心方块比"黑底"更容易被当成 bug**：`CjbDrawFlash` 与 738–746 的 `CjDrawQuad` 是两处实心白块，现在只在贴图加载失败时兜底。
12. **低层钩子（WH_MOUSE_LL / WH_KEYBOARD_LL）必须装在独立线程 + 自带消息循环，回调里禁止调引擎**。装在游戏主线程上时，每个鼠标事件都要排队等渲染，掉一帧就延迟一次输入；回调超时 Windows 还会静默降级钩子——表现就是"鼠标飘、不跟手"（2026-12-10 的漂移就是这么来的）。
13. **进程内不要再注册原始输入（`RIDEV_INPUTSINK`）**：Skyrim 自己用原始输入取鼠标，第二个注册会把事件抢走，鼠标直接死（实测注册后 11 秒相机矩阵不动）。反过来也说明：**软件 warp 光标不可能影响视角**，别再往那个方向查。
14. **凡是该贴在枪上的东西，别在宿主用屏幕空间画**：宿主拿不到枪口位置（客端相机是冻结的），`flash.bmp` 那颗星就是固定在中下偏上，看起来永远"在枪口上面"。火焰归客端（`PT_HUDFLASH`），宿主星默认关（`[Effect] HostFlash=0`）。
15. **不要强制 Skyrim 独占全屏**：用户屏幕 2560×1600（API 报 1707×1067 是缩放值），设 1920×1080 独占导致黑屏闪烁。当前配置是**无边框窗口 2560×1600**。

## 7. 下一步建议（按价值排序）

1. **客端 64 位化** → 才能启用共享纹理，把 30~50ms 的合成延迟压到 1 帧以内。需要换 64 位 SDL2/OpenAL/zlib，工程量大但方向明确。
2. **墙体遮挡**：照 SkyDoom 的 `bhkPickData` 初始化（collector + filter）实现射线，命中墙就不打人。
3. **手雷宿主化**：客端只发"投掷方向/速度"事件，宿主做抛物线 + 命中爆炸 + 范围伤害。
4. **命中特效贴 Skyrim 地形**：目前火花/轨迹都是宿主自绘的屏幕空间图元，可升级为读取材质后在命中面贴 decal。
5. ~~鼠标漂移~~ **已完成**：根因与修法见 §6.12/§6.13，DEVLOG 2026-12-10 19:02。

## 8. 当前部署状态（2026-12-10 21:22）

```
宿主 CjBridge.dll   Data\SKSE\Plugins\CjBridge.dll        （含 alpha 合成 + 自绘准星/火花/轨迹/火焰）
火焰贴图            Data\SKSE\Plugins\CjBridge\flash.bmp   （128×128 32bpp，黑底=A 通道；24bpp 原件在同目录 flash.orig24.bmp）
客端                D:\Janimemod\ac\ac_client.exe          （无窗口、1280×800、30Hz 导出、视角冻结、HUD 关）
SkyrimPrefs.ini     bFull Screen=0 / bBorderless=1 / 2560×1600
                    bMouseAcceleration=0 / bGamepadEnable=0（调试期加的，与漂移无关，可留可去）
launch_v2.cmd       已去掉 start /MIN（客端本身 SDL_WINDOW_HIDDEN，再最小化会让隐藏的 GL 窗口卡住）
命中反馈            processHit / PlayImpactEffect / ApplyDecal / 世界射线（详见 §9.5）
客端自愈            看门狗 2 秒无帧 → 拉起 ac_client.exe（`[Test] GuestRespawn=1`）
里程碑备份          backup\2026-12-10_2122_hitfx-working\（删改前先从这里回滚）
```

## 9. 一句话现状

> 像素桥本身已经通了：Skyrim 的世界 + 客端的手/枪/动画/火焰/轨迹/命中效果，输入和伤害都走通了。
> 剩下的两件事是**延迟（要 64 位客端）**和**手雷**；**遮挡**随世界射线一起做掉了（§9.5）。
> 鼠标"漂移"已解决，根因是**我们自己的低层钩子**（装在渲染线程 + 回调里调引擎），不是设备/Edge。
> 现在的输入路径：钩子在独立线程 + 回调只读原子量；不要再往"外设噪声"方向查。

## 9.5 命中反馈（2026-12-10 21:22 打通）

| 目标 | 实现 | 备注 |
|---|---|---|
| 活人 | `processHit`（`HitData::Create` + 手填字段） | 地址从近战命中函数的 CALL 解析：`RELOCATION_ID(37673,38627)` + `REL::Relocate(0x3C0,0x4A8)` |
| 尸体 | **同一行 `processHit`，伤害给 1 点真实值** | 0 伤害会被引擎忽略（这是"尸体没反应"的真因） |
| 尸体喷血 | `BGSImpactManager::PlayImpactEffect(ref, race->impactDataSet, 骨骼名, dir, 100, true, true)` | 两个 rotation 参数必须 true；脚/小腿骨骼会被拒，失败重试 Spine1 / Pelvis |
| 地面血印 | `BGSDecalManager::ApplyDecal` + 命中点向下射线 | 尸体皮肤不吃贴花 |
| 表面扬尘 | Havok `hkpWorld::CastRay` → 材质 → `impactMap.find` | 材质取不到时按模型名挑 dirt/dust/stone/wood，绝不选血肉条目 |
| 遮挡 | 静态物更近则停 | 容差 `+radius`，否则躺地的尸体永远被地面挡掉 |

**别再重走**：`DoDamage` 无犯罪/敌意；`HandleHealthDamage` 本项目不扣血；
`PlayImpactEffect` 传 false,false 返回 1 但不播；原版没有名字含 "blood" 的 effect shader；
手搓粒子形状不像原版，只在原生路径不可用时兜底。

## 10. 调试开关与日志（`CjBridge.ini`，改完重启游戏生效）

运行时产物：`cjbridge.log`（宿主）、`guest.log`（客端）、`aim.log`（每帧角度，`[Aim] Log=1` 时写，
游戏运行时文件被独占，退出后才能读）。

```ini
[Effect] HostFlash=0     ; 宿主屏幕空间火焰，关（火焰归客端 3D 粒子）
[Aim]    Log=1           ; 每帧写 aim.log：毫秒,角色yaw,角色pitch,相机yaw,rotIn.x,rotIn.y（弧度）
         KillDrift=0     ; 防漂移闸门，已证伪并留作死代码，保持 0
[Hit]    Marker=0        ; 准星命中标记（不是原版元素）
         Impact=1        ; 种族血肉 impact（活人/尸体同一套）
         Decal=1         ; 地面血印
         CorpseNative=1  ; 尸体走原生命中管线（0 = 回落手搓粒子）
         Stagger=1       ; 行为图 staggerMagnitude/Direction
         StaggerMag=60   ; 60 = 0.60
         DamageScale=100 ; 伤害倍率
         Blood=0 Sparks=0; 自绘粒子（默认关，原生路径失效时兜底）
[Test]   Hooks=1         ; 低层键鼠钩子（0 = 不装，开火失效，只用于二分）
         GuestRespawn=1  ; 客端停摆 2 秒自动拉起
         Clip=1          ; ClipCursor
         Fusion=1        ; ApplyFusionView + 战斗控制
```
