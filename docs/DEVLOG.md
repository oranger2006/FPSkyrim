# 开发日志 — CjBridge（Skyrim × AssaultCube 像素桥）

记录按时间倒序不重要，按**决策 → 实现 → 验证 → 踩坑**组织。数值全部来自日志或自测输出。

---

## 2026-12-14 · 归档本机可用版本

- 玩家反馈自由模式拔刀在读档初期曾短暂无响应，稍后恢复，并确认当前版本好用。尚未定位初期延迟的原因。
- 以 MO2 已部署的宿主和现用 AC 客端制作运行包。宿主 SHA-256 为 `05189444c585b6e90ddaabc914aa638b75297288920d9044d9b6970a407f6a6f`。保留部署用 INI 及游戏 Data 中的插件资源。
- 工作区已回退对话期间拦截开火的改动，保留空中弹点的射线重试与命中来源日志。该源码改动尚待编译和游戏内验证。运行包沿用上述部署 DLL。

## 2026-12-09 夜 ~ 2026-12-10

### 1. 路线确定：像素桥 + 换客端

- 放弃 CS 1.6 作为客端（队伍/买枪/出生流程太重，`bridge: health = 0` 长期无解）。
- 选 AssaultCube：自带 bot、出生即有枪、相机是全局 `camera1->o / yaw / pitch`、源码 5.7 MB。
- 桥的分工定为：
  - 宿主（Skyrim）：世界、NPC、光照、UI、射线命中与伤害
  - 客端（AC）：武器模型与动画、开火、手雷、弹道视觉
- 写入 `docs/PLAN.md`（§10 锁第一人称+隐藏身体、§11 武器保留/UI 不迁移、§12 交互定稿）。

### 2. 客端编译与无窗口

- `source/vcpp/assaultcube.sln` 需要 v142 工具集，本机只有 v143 → 用 `/p:PlatformToolset=v143` 覆盖，编译通过。
- 产物 `bin_win32/ac_client.exe`，运行目录 `D:\Janimemod\ac`（含 packages/config/mods + 6 个 DLL）。
- 无窗口：`SDL_CreateWindow(..., SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN | flags)`。
- 验证：进程在跑、`MainWindowHandle == 0`、标题为空。

### 3. 帧导出（颜色）

- 初版在 `main.cpp` 帧末 `glReadPixels`，导出到共享内存 `Local\CJBRIDGE_v1`（magic `0x4A42434A`，1280×720 RGBA）。
- 自测：14 秒 2362 帧，颜色均值非零。
- **深度导出后来砍掉**：每帧 3.7 MB，且武器层不需要遮挡（Skyrim 自己的第一人称手也画在最上层）。

### 4. 画面正确性三连修

| 现象 | 原因 | 修法 |
|---|---|---|
| 纯黑 | 宿主坐标直接写进客端相机，位置落到地图外 | 只同步朝向，位置留本地 |
| 静止不动 | 隐藏窗口收到 MINIMIZED 事件 → `if(!minimized)` 挡掉渲染 | `minimized = 0` 强制继续 |
| 画面拉伸 | 导出 640×360 却按整屏绘制 | 客端窗口固定 1280×720，宿主 `BRIDGE_W/H` 同步 |

### 5. 菜单问题（三次才成）

1. 塞 Esc/Enter → 在 main menu 和 multiplayer menu 之间来回切（注入按键互相打架）。
2. 改成"2 秒不变就关菜单" → 编译不过（`curmenu` 是 menus.cpp 内部变量，链接失败）。
3. **最终：直接不画菜单**（`renderhud.cpp` 里删掉 `if(menu) rendermenu();`），菜单逻辑还在但不进导出帧。

### 6. 相机同步

- 宿主每帧发 `camPos` + forward + `GetAngleX()` 的俯仰角。
- 客端：
  - yaw = `atan2f(-fy, fx) + 90`（`-fy` 是左右反向的修正）
  - pitch = `-camRot[3]`（宿主 pitch 向上为正，客端相反）
- 验证：左右/上下方向与 Skyrim 一致（上下曾在 forward.z 恒为 0 上卡了很久——因为身体基向量永远直立）。

### 7. 输入通道

- 宿主 `WH_MOUSE_LL` 钩子：
  - 左键 → `pad[1]` bit0
  - 右键 → `pad[1]` bit1（并 return 1 吞掉，避免 Skyrim 格挡）
  - 滚轮 → `pad[3]` 上下计数器（并吞掉，避免 Skyrim 缩放视角）
- **踩坑**：`InstallInputHooks()` 定义了但一直没被调用，日志里没有任何 `input:` 行；补上调用后才通。

### 8. 武器与射击

- 开火：客端 `player1->attacking = true/false`（走游戏自己的武器逻辑）。
- 换武器：`weaponsel` / `nextweaponsel` / `lastattackweapon` 三个指针一起改（只改 `gunselect` 不生效）。
- 滚轮只能换一次：宿主原先写"档位"，改成 **上下计数器** 后可以连续滚。
- 循环范围：从"固定三把"改成"玩家实际持有的所有武器槽"（游戏共 9 类）。
- 无限弹药：每帧把 `ammo[]`/`mag[]` 填满。
- 狙击开镜：`sniperrifle::setscope(!scoped)`；遮罩 `drawscope()` 需要 **2D 正交投影 + 混合** 才正确（否则贴到地面、PNG 透明区变黑）。

### 9. 渲染内容收敛（关键设计）

最终导出帧 = **武器 + 枪口火焰 + 弹道 + 手雷 + 原版 HUD**，背景洋红由宿主抠掉：

```
glDrawFrame:
  世界照常渲染（加载 skin/材质，像素随后丢弃）
  → glClear 洋红
  → renderbounceents()                手雷
  → render_particles(PT_HUDFLASH)     枪口火焰
  → drawhudgun()                      武器（内部触发开镜遮罩）
  → 各层 2D / gl_drawhud()            原版 HUD
  → CjbExport()                       导出
```

- 命中贴花（`PT_DECAL_MASK`）**不画**：它们属于客端地图，与 Skyrim 地形无关。
- 世界像素被洋红覆盖，所以 Skyrim 的世界能透出来。

### 10. 宿主侧

- 合成点在 `MenuManagerDrawInterfaceStart`（REL 82084），UI 之前 → Skyrim 的 UI 保留。
- 锁第一人称 + 隐藏身体（每帧重设，引擎会复位剔除标记）：
  `PlayerCamera::ForceFirstPerson()`、`Get3D()` / `Get3D(true)` 的 `SetAppCulled(true)`。
- 生命周期：`DllMain(DLL_PROCESS_DETACH)` 枚举进程杀掉 `ac_client.exe`；启动器也等待 Skyrim 退出后清理（隐藏窗口不会自己关）。
- 自绘准星 `skyrim/crosshair.h`：
  - 第一版输入布局设成 nullptr → 几何塌成 1px 蓝条
  - 重写为 **SV_VertexID 生成四边形**，尺寸取自当前 RenderTarget，四条棒各一次 Draw(6)

### 11. 客端地图处理（进行中）

- 目标：客端不需要地形，只要一块地板（重力/手雷用）。
- 尝试顺序：
  1. 换 `ac_douze`（现成最平的地图）→ 仍会撞墙
  2. 玩家固定在地图中心 + 越界回收 → 位置稳定，但中心点不是空地
  3. **最终：`setupworld()` 末尾把整张网格铲平**（`type=SPACE`, `floor=0`, `ceil=16`, `vdelta=0`）
     → 任何地图加载后都是 512×512 的平地
- 自测：启动不崩，进程存活。

---

## 当前状态一览

| 项 | 状态 |
|---|---|
| 客端无窗口渲染 + 导出 | ✅ |
| 宿主编译/合成/抠像 | ✅ |
| 相机朝向同步（yaw/pitch） | ✅ |
| 左键开火 / 滚轮换枪 / 右键开镜 | ✅ |
| 无限弹药 | ✅ |
| 原版 HUD 进画面 | ✅（客端 HUD 导出） |
| 枪口火焰、弹道、手雷 | ✅ |
| 命中贴花 | ⛔ 已关闭（应交给宿主） |
| 锁第一人称 + 隐藏身体 | ✅ |
| 客端地图铲平 | ✅ 已实现，待你验证手感 |
| 宿主自绘准星 | ⚠️ 已实现但有问题（可能被客端 HUD 准星取代） |
| 宿主射线命中 + Skyrim 地形联动 | ❌ 未开始 |
| 对 NPC 伤害 | ❌ 未开始 |

## 下一步

1. 验证铲平后的手雷手感
2. 决定准星归属（宿主自绘 vs 客端 HUD）——**建议只留一个**
3. 宿主射线：左键 → Skyrim 物理射线 → 命中点生成 Skyrim 命中特效
4. NPC 伤害：射线命中 Actor → `ApplyDamage`
5. 清理：`docs/STATUS.md` 与本日志合并

## 调试工具

```
cjcheck.exe   读共享内存：帧号 / 颜色均值 / 深度
pix.exe       读指定像素：验证洋红与武器像素
guest.log     客端：cam / input: switched / scope
cjbridge.log  宿主：相机矩阵 / input: / composited N frames
```


---

## 2026-12-10 18:10 枪口火焰贴图去黑底（BMP alpha 化）

### 决策

- 用户要求"把火焰 bmp 直接扣去黑底"。原做法靠**加法混合**让黑底自然不贡献（`flashfx.h` 初版注释即如此），
  但这条前提有两个漏洞：① 24bpp 贴图的 alpha 恒为 255，换任何混合模式黑底立刻现形；
  ② 贴图里本来就有约 49% 的像素是 L>0 的暖色烟雾晕，tint 乘 3.0 后是一大块亮斑，边界被 128×128 的贴图范围切齐。
- 结论：把黑底**烘进 alpha 通道**，让"黑"变成真正的 0 覆盖率；颜色字节保持原样（over-black 前提下，
  文件里的 RGB 本身就是"光叠在黑上"，即 premultiplied）。

### 实现

| 位置 | 改动 |
|---|---|
| `skyrim/flash.bmp` | 24bpp → **32bpp BITMAPV4HEADER / BI_BITFIELDS**（显式 BGRA 掩码，任何解码器都认 alpha）；`A = max(R,G,B)`，RGB 不变。全透明像素 8401/16384（51%）。原件存 `flash.orig24.bmp` |
| `skyrim/flashfx.h` | 加载器支持 24/32bpp，按 `bfOffBits` 定位像素（V4 头把像素推到 122 字节）；PS 返回 `float4(c.rgb*tint.rgb, c.a)`；32bpp 走 premultiplied-over（`ONE / INV_SRC_ALPHA`），24bpp 回落到原加法混合 |
| `skyrim/plugin.cpp` | 两处**实心占位方块**（`CjbDrawFlash` 与 738–746 的 `CjDrawQuad`）改为仅在贴图未加载时兜底——它们才是"方块"的直接来源 |

### 验证

- `System.Drawing.Bitmap` 独立复核：`Format32bppArgb`，四角 `A=0`，星心 `A=246`（此前 BI_RGB 32bpp 会被 GDI+ 读成 `Format32bppRgb`，alpha 丢失，故改用 V4 头）。
- 宿主编译通过，DLL 内嵌 HLSL 已是 `c.rgb * tint.rgb, c.a`；已部署 DLL + flash.bmp。
- 屏幕空间没有可信验证手段（需进游戏），下面这张是解析式模拟：天空底 (96,134,186) 上，左=旧加法、右=新 keying。
  `docs/flash_before_after.png`

### 踩坑

- 参考：不要用"减法阈值 + 硬 key"（`smoothstep(L,6,56)`）。over 混合下 `dst*(1-a)` 会在中间调啃出一圈**暗环**，
  星形边缘变成脏褐色描边。取 `a = L`（线性、与 RGB 同步）才自洽——中间调 a 小、RGB 也小，两者抵消。
- 32bpp BMP 若仍写 BI_RGB，GDI+ 当它是 24bpp 处理，alpha 直接丢；要跨工具可读必须写 V4 头 + BI_BITFIELDS。


---

## 2026-12-10 18:15 真正的"黑底"在客端：muzzleflash 四边形的 alpha

### 定位（代码级，不是猜）

- `rendergl.cpp:1217` 仍每帧调 `render_particles(curtime, (1 << PT_HUDFLASH) | (1 << PT_SHOTLINE))` ——
  HANDOFF 里"枪口火焰粒子关闭"的说法是**错的**，HUD 火焰一直在画。
- `renderparticles.cpp:306`：`PT_HUDFLASH` 用 `glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_COLOR)`，
  **没有分离 alpha 通道**。贴图是不带 alpha 的 `muzzleflash.jpg`（24bpp，采样出来 alpha 恒 1），
  于是 alpha 结果恒为 `1 + dst.a*(1-1) = 1` —— 整个四边形（含纯黑像素）都被写成**不透明**。
- 客端 FBO 每帧清成 (0,0,0,0)，宿主按 alpha 合成 → 那块"不透明的黑"就是用户看到的黑底方块。
  所以改宿主 `flash.bmp` 当然没用：黑底根本不在那张图里。

### 修法（只换图，逻辑不动）

| 位置 | 改动 |
|---|---|
| `ac/packages/misc/muzzleflash.png` | 新增：由 jpg 转 32bpp PNG，`A = max(R,G,B)`（黑→0）。原生 jpg 保留未动 |
| `renderparticles.cpp:202` | `textureload("packages/misc/muzzleflash.jpg")` → `.png`。其余混合/粒子逻辑一行没改 |
| `ac/ac_client.exe` | 重编 v143/Win32 并部署 |

- 混合公式复核：黑像素 `src=(0,0,0,0)` → `dst.a = 0 + dst.a*(1-0) = dst.a`，透明的仍是透明；
  亮部 `src.a≈1` → 照旧覆盖。**不需要改 GL 状态**，alpha 本身就够。
- 三种候选方案里没选另两条：① 把 PNG 字节塞进 `.jpg` 文件名（SDL_image 按魔数识别，能过但太脏）；
  ② 直接从 1217 去掉 `PT_HUDFLASH`（会连客端 3D 枪口的火焰一起砍掉）。

### 教训

- **"黑底"先问是谁画的**。同屏有两套火焰（客端 3D 粒子、宿主 `flash.bmp`），
  只看画面分不清哪一套，必须读到 `glBlendFunc` 才算证据。
- 带 24bpp 贴图的 `GL_ONE, GL_ONE_MINUS_SRC_COLOR` 在**带 alpha 的 RT** 上等于"画不透明的一层"，
  这个组合只有在不透明屏幕上才表现正常。


### 18:17 补：火焰位置——宿主屏幕空间星根本不可能跟枪口

- 用户反馈"火焰跑到枪口上面去了"。原因就是我 18:08 加的那颗宿主星：它在**屏幕空间固定坐标**
  （clip x∈[-0.06,0.06], y≈-0.06～0），**不读任何枪口位置**，所以永远固定在屏幕中下偏上的那一点。
- 客端本来就有一条正确的火焰路径：`PT_HUDFLASH` 在 3D 里挂在枪口（`sethudgunperspective(true)` + `drawhudgun()` 之后），
  之前被 24bpp 贴图（alpha 恒 1 → 整块不透明）污染，才被宿主的屏幕空间星"顶替"。
- 归属改回客端：宿主星默认关闭（ini `[Effect] HostFlash=0`，留 1 可复现旧效果），两处实心白块一并关。
- 顺带修掉客端一处重复调用：`render_particles` 被连调两次，第二次又重画了一遍弹道（`PT_SHOTLINE` 画两遍 = 更亮）。
- **教训**：屏幕空间画的东西凡是"应该贴在某个 3D 物体上"的，都是错的——宿主拿不到枪口，只有客端知道。


---

## 2026-12-10 18:28 瞄准漂移：先测量，再上"原始输入"闸门

### 先测量（不靠人肉试）

| 手段 | 结果 | 含义 |
|---|---|---|
| `tools\rawinput_probe.exe 30`（新写：RIDEV_INPUTSINK 收原始鼠标，按设备名统计） | **19 个鼠标类设备，30 秒零事件** | 静止时没有任何设备在发 delta，所以不是"设备噪声" |
| `tools\cursor_watch.exe 20` | `warps=0`，"all movement came from real mouse motion" | 桌面上也没人在 warp 指针 |
| `XInputGetState` 四槽 | 全部 1167（未连接） | 有 `XBOX Synthetic Gamepad Bus` 设备节点，但没有活动手柄，排除摇杆漂移 |

结论：漂移**只在游戏内发生**，且静止时既没有原始输入、也没有 warp —— 说明进游戏后有东西在喂"游戏自己看不见来源"的位移。

### 修法：原始输入做真值闸门（来源无关）

- 宿主起一个消息专用窗口线程，`RegisterRawInputDevices`（`RIDEV_INPUTSINK`）收原始鼠标样本。
- 每帧：**没有原始样本，就不许转**。角度相对上一帧有小幅变化 → 判定为漂移，`SetAngle` 写回（`TESObjectREFR::SetAngle`，x=pitch / z=yaw，单位弧度）。
- 大跳（>5°）照旧放行（菜单、传送、脚本转场）；真正动鼠标时 `rawNow>0` 直接放行，所以正常瞄准不受影响。
- **失效安全**：原始输入没被确认收到过 ≥3 个样本前，闸门一律不介入（注册失败 = 行为与改动前完全一致，不会把视角锁死）。
- 顺带：`CjbClipCursor` 原来每帧调一次 `ClipCursor`（60 次/秒的系统调用），改成只在裁剪矩形变化时调。
- 开关：`[Aim] KillDrift`（默认 1）。

### 自证

日志会打 `drift guard: armed (raw input confirmed)` 和 `drift guard: put back N frames, yaw X rad`。
- 有 `put back` 数值 → 漂移确实被按住，数值就是原本会漂多少。
- 一直 0 → 漂移来源是**真实**原始输入（触摸板/数位板），那要走禁用设备那条路（本机 `Wacom_Tablet`/`TabletDriver`/`TabletServer`/`HuionTablet`/`AsusPTPService` 都在跑）。


### 18:32 事故复盘：注册原始输入会把 Skyrim 的鼠标彻底掐死

**现象**：装上 18:28 那版后"鼠标完全动不了"。

**日志证据**（`cjbridge.log`，18:29:45 那次运行）：
```
[18:30:05] drift guard: raw input listening
[18:30:08] drift guard: armed (raw input confirmed)
[18:30:40..18:30:51] node m=[0.593 -0.805 ...]   ← 矩阵 11 秒一个像素都没变
```
而且 **`put back` 一行都没有** —— 说明闸门根本没在"写回角度"，是**游戏自己的鼠标输入断了**。

**原因**：Skyrim SE 通过**原始输入**取鼠标。进程内再 `RegisterRawInputDevices`（`RIDEV_INPUTSINK`）会把这个设备类的目标窗口抢走，
游戏就再也收不到 WM_INPUT —— 视角完全不动。**这只跟注册有关，跟闸门逻辑无关**。

**处置**：注册与闸门全部移除（`CjStartRawInput` 不再调用，DLL 里已查不到 `CjBridgeRawInput` 字符串）。保留 `ClipCursor` 的"只在变化时调用"改动。

**顺带得到一个重要事实**：既然 Skyrim 走原始输入，那么**软件 warp 指针（Edge / SetCursorPos）根本影响不了视角**——
HANDOFF 里"msedge warp 光标导致漂移"的推论八成是错的。漂移若成立，只可能来自：
① 真实设备的原始 delta（鼠标传感器 / 触摸板 / 数位板相对模式）；
② 引擎自己的鼠标平滑/加速把微小抖动放大成"滑动感"。
已把 `bMouseAcceleration=0`、`bGamepadEnable=0` 写进 `SkyrimPrefs.ini`（备份 `.cjbridge.bak`）。

**下次测量的正确姿势**：不要自己注册原始输入，而是 **subclass 游戏自己的窗口**，在它的 WndProc 里旁路统计 WM_INPUT
（设备名 + 每秒累计 delta），再把消息透传给原 WndProc —— 这样既拿得到数据，也不会抢走游戏的输入。


### 18:36 客端第 9 帧停摆 → 回退渲染顺序；漂移改用"量表"

**枪没了 / 画面错乱的证据**：
```
[18:33:13] composited 1 frames (guest 9)
[18:33:19] composited 301 frames (guest 9)      ← 客端帧号卡死在 9
[18:34:15] composited 901 frames (guest 9)
```
`guest.log` 最后一次启动只剩 1 行 yaw 就没了；launcher 最后一次 `taskkill` 还杀到了一个 PID ——
即**客端进程活着但渲染线程不走了**（不是崩溃，崩溃会没有进程可杀）。宿主继续合成**同一张旧帧**，
于是枪不动、画面和视角脱节。

**处置**：把上一轮唯一动过的客端渲染顺序（`render_particles` 提到 `drawhudgun` 之前）**回退**成 AC 原版顺序；
顺手保留两处安全改动：① 两次 `render_particles` 合成一次（原来曳光被画两遍）；② `parttex[pt.tex]` 空指针保护 +
`muzzleflash.png` 加载失败会 `conoutf` 报出来（防止贴图没加载时 `parttex[6]->id` 直接崩）。

**漂移**：不再靠手感判断。新增 `[Aim] Log=1` —— 每帧写 `aim.log`（`毫秒,yaw,pitch`，弧度）。
分析口径：匀速斜坡 = 有东西在稳定地推；来回过冲 = 平滑/低帧；随机抖动 = 传感器。
已知排除：静止设备原始输入（probe 30s 零事件）、光标 warp（cursor_watch 20s 零 warp）、手柄（XInput 无设备）。
新增事实：**Skyrim 走原始输入**，所以软件 warp 理论上影响不到视角 —— 这条推翻了 HANDOFF 里的旧结论。


### 18:40 更正：回退渲染顺序是错的；客端启动阶段本来就会卡死

**我错在哪**：把"枪没了"归因到自己那次渲染顺序改动，回退了。用户指出顺序改的是对的 —— 确实如此。

**真实证据**（把 `guest.log` 按 `map: opened ground` 切段，共 47 次启动）：
```
19 / 47 次启动在 1~70 行 yaw 内就结束，且全部 camValid=0（桥还没连上）
```
即**客端在启动阶段自己停摆是历史性偶发问题**，与渲染顺序无关。18:33 那次（第 46 段）正好踩中 —— 宿主侧看到 `guest 9`。

**处置**：
1. 恢复渲染顺序：火焰 + 曳光在 `drawhudgun()` 之前画（枪盖住火焰）。
2. `launch_v2.cmd` 去掉 `start /MIN` —— 客端本身是 `SDL_WINDOW_HIDDEN`，再叠一层最小化，等于让一个最小化的 GL 窗口跑渲染，是启动卡死的合理嫌疑。
3. 宿主加看门狗：客端帧号 2 秒不动就记
   `WARNING guest stalled: frame counter stuck at N for M ms` —— 下次"枪没了"能立刻分清是**客端卡死**还是**武器层没画**。


---

## 2026-12-10 19:02 漂移定位：插件开着（客端关）也飘 → 问题在插件的输入路径

### 二分结果

| 配置 | 结果 |
|---|---|
| 原版（插件 + 客端都关） | **不飘** → 排除外设/驱动/引擎手感 |
| 插件开、客端关（无合成、无 16MB 上传） | **飘** → 问题在插件自身，与客端和合成无关 |

### 那一局的 `aim.log`（191.7 s，11040 帧，57.6 fps）

- 97.5% 的帧完全静止；最长静止段 **152.3 秒，actor yaw 净变化 0.0000°，相机 yaw 净变化 0.0000°**
- `PlayerCamera::rotationInput` 全程**恒为 0**（说明它在我们的钩子之前就被消费掉了，这个探针没用）

结论：静止时不飘 —— 用户说的"飘"是**移动鼠标时的手感/轨迹异常**，不是静止漂移。

### 两个真问题（都在输入路径上）

1. **低层钩子装在了渲染线程上**。`WH_MOUSE_LL`/`WH_KEYBOARD_LL` 的回调在"安装钩子的那个线程"上派发，
   而原来是游戏主线程 —— 等于每个鼠标事件都要排在渲染后面，掉一帧就延迟一次输入，Windows 还会因回调超时降级。
   → 改成**独立线程 + 自带消息循环**（`CjHookThread`）。
2. **钩子里调引擎单例**：`RE::UI::GetSingleton()` 两次 + 读 `menuStack`，每个鼠标事件都做一遍。
   这正是 HANDOFF §6.3 明令禁止的"低层鼠标钩子里做重活"。
   → 菜单状态改成游戏线程每帧缓存一个 `std::atomic<bool>`，钩子只读原子量。

### 隔离开关（已内置，改 ini 即可，不用重编）

```ini
[Test]
Hooks=1     ; 低层键鼠钩子
Clip=1      ; ClipCursor
Fusion=1    ; ApplyFusionView + 战斗控制
```


### 19:05 确认：不飘了（用户实测）

改完上一条那两处（低层钩子搬到独立线程 + 钩子内不再碰引擎单例），用户实测 **"不飘了"**。
根因判定成立：**鼠标事件被渲染线程卡住**，不是设备噪声、不是 Edge warp、不是引擎手感。

**为什么之前一直查错方向**（值得记住）：
- 我一直在找"静止漂移"，测的是 `PlayerCharacter::GetAngleZ/X`；后来才加上 `PlayerCamera` 的 yaw。
- 日志给的是"152 秒静止、净变化 0.0000°"——数据没错，但**测的不是用户感知的东西**：
  用户说的是"**移动鼠标时**手感/轨迹异常"，这在静止日志里永远不会出现。
- 教训：症状是"手感"时，先量**运动中的响应**（输入事件时间戳 vs 视角变化帧），别量静止稳定性。

**正确做法（已落地）**：
1. `WH_MOUSE_LL`/`WH_KEYBOARD_LL` 装在**独立线程 + 自带消息循环**。钩子回调在"安装钩子的线程"派发，
   装在主线程等于让鼠标事件排在渲染后面。
2. 钩子回调里**禁止**调用引擎（`RE::UI`、`menuStack` 等）；菜单状态改成游戏线程每帧写 `std::atomic<bool>`。
3. 顺带保留：`ClipCursor` 只在裁剪矩形变化时调（原来每帧 60 次系统调用）。

**另有两条不能忘的负面知识**：
- 进程内再 `RegisterRawInputDevices`（`RIDEV_INPUTSINK`）会**夺走 Skyrim 的鼠标**（18:29 实测：注册后相机矩阵 11 秒不动）。
  → 由此也得到正结论：**Skyrim 走原始输入，软件 warp 光标无法影响视角**，HANDOFF 里"msedge warp"那条旧推断是错的。
- 低层钩子里读引擎状态 = 回调超时 → Windows 静默降级/摘钩，表现为"手感越来越差"。


---

## 2026-12-10 19:15 命中反馈 P1+P2（P3 按用户要求暂不做）

### 问题

`HandleFire` 只调 `Actor::DoDamage(float, Actor*, bool)` —— 这是最低层的扣血接口，
箭矢命中时的表现（血肉冲击特效、血雾、贴花、受击反应）全在更高层，被我们整条绕过了。

### P1 宿主自绘（新增 `skyrim/glow.h`）

- 程序化径向发光着色器：像素着色器按归一化半径算衰减（`pow(saturate(1-r), falloff)`），
  带横纵比参数做拉伸；加法混合，且 **只写 rgb、不动目标 alpha**（避免破坏合成语义）。
- 之前所有特效都是 `CjDrawQuad` 纯色方块，现在火花/血雾/命中标记统一走这个发光元语。
- 粒子系统：192 槽环形池，宿主每帧积分（速度+重力），投影后按 `400/z` 缩放尺寸、按寿命淡出。
  血 = 重、暗、向后溅（`0.85,0.10,0.06`，重力 900）；火花 = 快、亮、沿弹道前冲（重力 320）。
- 命中标记：准星四角短刻向外弹开 180 ms，**击杀变红**。

### P2 原生血肉冲击（"就是被箭射中"的那一套）

```cpp
BGSImpactManager::GetSingleton()->PlayImpactEffect(actor, actor->GetRace()->impactDataSet,
                                                   nodeName, dir, 100.0f, false, false);
```

- impact set 直接取**目标种族的** `TESRace::impactDataSet`（NPC 的血肉数据，和箭矢用的是同一个）
- `nodeName` 取**离命中点最近的骨骼节点**（递归 4 层比较 world.translate）→ 血从被打中的地方喷
- 构造体/机械没有 impact set，自动跳过

### 开关（`CjBridge.ini`，改完重启生效）

```ini
[Hit] Marker=1   ; 准星命中标记（击杀变红）
      Impact=1   ; 原生血肉冲击
      Blood=10   ; 每次命中的血粒子数
      Sparks=8   ; 每次命中的火花数
      Scale=100  ; 粒子尺寸倍率（100 = 默认）
```

日志会打 `glow shader ready`、`hit fx: marker=.. impact=.. blood=.. sparks=.. scale=..`、
以及每发命中的 `hit fx: race impact 0x........ at node '...'` —— 名字能直接看出打在哪个部位。

### 没做

P3（用 `Actor::HandleHealthDamage` 接管受击/僵直/仇恨）按用户要求暂停；
致命一击仍是 ActorValue 直扣（HANDOFF §6.5 的崩溃点保持原样）。


### 19:19 「跟改之前没区别」的真正原因：宿主自绘层从来没被画过

用户反馈命中特效"跟改之前没区别"。查代码发现：

```cpp
static bool g_showCross = false;   // off: its draw disturbs the UI state (black screen)
...
if (ctxNow && rwNow && g_inWorld.load() && g_showCross) {   // ← 整个自绘块都在这道门后面
    ...准星、火焰、曳光、火花/粒子、命中标记...
}
```

`g_showCross` 默认 **false** → 宿主自绘的一切（准星、火焰贴图、曳光、火花）**一帧都没画过**。
所以"改之前"和"改之后"在画面上当然没区别——之前也没有。HANDOFF 里以为火花/曳光在跑，是错的。

**修法**：把战斗反馈（曳光 + 粒子 + 命中标记）从 `g_showCross` 门里拆出来，独立函数
`CjbDrawCombatOverlay()`，无条件绘制，并**完整保存/恢复 D3D 状态**（blend / depth-stencil / rasterizer /
VS+PS / input layout / topology / viewport）——历史上"画准星导致黑屏"应该就是没做状态恢复。
准星本身仍留在 `g_showCross` 开关后面。

**P2 其实已经在跑了**（日志为证），只是没有自绘层配合时观感很弱：
```
[19:17:53] hit fx: race impact 0x000C190F at node 'NPC Spine [Spn0]'
```
且部位永远是 Spine —— 骨骼搜索只下探 4 层，宁可用躯干。若要"打哪喷哪"，需要加深搜索并用骨骼世界坐标。


### 19:25 改成"原版口径"：去掉自绘，改用行为图 stagger

用户反馈：命中标记不要；自绘血雾"完全不像原版"。查了本地 CommonLibSSE-NG 头文件（API 的事实来源）并检索了
同类受击框架（Core Impact Framework / POISE / Precision），原版"被弓弩射中"的可复现机制是这两条：

1. **血肉冲击**：`TESRace::impactDataSet` → `BGSImpactManager::PlayImpactEffect`（原本就在做）
2. **受击动画（flinch/stagger）**：由行为图变量驱动 —— `FixedStrings.h:167/168` 暴露的
   `staggerMagnitude` / `staggerDirection`（0x4A8 / 0x4B0），`Actor` 经
   `TESObjectREFR → IAnimationGraphManagerHolder` 继承 `SetGraphVariableFloat`

另一条结论：CommonLibSSE-NG **没有**暴露接收 `HitData&` 的伤害入口，只有
`DoDamage(float, Actor*, bool)` 与虚函数 `HandleHealthDamage(Actor*, float)`。
所以"造一个原生 HitData 打过去"这条路在头文件层面走不通，行为图变量是可行且干净的做法。

**本轮改动**：
- `[Hit] Marker=0`（命中标记按用户要求关闭）
- `[Hit] Blood=0 / Sparks=0`（自绘血雾/火花默认关 —— 它们就是"不像原版"的来源，仍可用开关打开）
- 新增 `CjbNativeStagger`：以攻击者方位算相对角（0=正面），写入 `staggerMagnitude` / `staggerDirection`
- 命中点骨骼搜索深度 4 → 8，血更可能从正确部位喷出


### 19:33 三个问题一个根因：伤害走了引擎看不见的路径

用户报：①受击完全没反应（血、动作都没有）②不会被通缉 ③打三四枪后血条还很长却一枪毙命。

**根因**：一直用 `Actor::DoDamage(float, Actor*, bool)` / `DamageActorValue` 直接扣血。
这条路径**不会让游戏认为"玩家打了这个 NPC"** → 没有受击反应、没有 aggro、没有犯罪上报（无赏金）。
日志里的 "hp 155.2 -> 59.2"（请求 48，实际掉 96）说明这条路还会叠加难度倍率，
而我们的"是否致命"判断用的是名义伤害 → 判定非致命、实际被打死，这就是③。

**改动**：
- 伤害改走 `Actor::HandleHealthDamage(pl, dmg)`（虚函数 0x104，引擎自己的"被 X 打了"入口）+ `SetBeenAttacked(true)`。
- **致命击仍被钳走**：`lethal` 时把请求量压到 `(before-1)/multiplier`，最后一滴走 ActorValue（避免重入死亡代码，HANDOFF §6.5）。
- **伤害倍率自校准**：用上一发的实测 `landed/requested` 比例预测致命性（钳在 0.25~4），不再靠名义值判断。
- **半自动改成"按下即发一发"**：原来按住不放会按 interval 连发，"点一下"其实打了 2~3 发，相当于隐性翻倍。
- 日志加 `scale=..`，能直接看出实际倍率。


### 19:38 HandleHealthDamage 实测无效 → 退回 DoDamage；删除黄色曳光

- 日志证据：`fire: slot=6 hit Olfina Gray-Mane dmg=66 scale=1.00 hp 75.0 -> 75.0`（连打多发血量纹丝不动），
  只有被判为致命、走 ActorValue 的那一发才掉血（`hp 75.0 -> -15.0`）。
  **结论：`Actor::HandleHealthDamage(pl, dmg)` 在这个运行时上不负责扣血**，别再往这个接口上试。
- 保留 `SetBeenAttacked(true)`（不扣血，但能让 AI 知道"被打了"，是赏金/敌意的前提），伤害回到 `DoDamage`。
- 保留自校准倍率与"半自动按下即发一发"两个修正。
- **删掉黄色子弹轨迹（曳光）**：`CjTracer` / `CjbAddTracer` / `CjbDrawTracers` 全部移除，调用点清零。


### 20:01 尸体打不出血：射线把死人跳过了

用户反馈：活着命中效果很好，**死后继续打没有喷血**。

原因在 `HandleFire` 的射线筛选：
```cpp
if (!actor || actor == pl || actor->IsDead()) continue;   // ← 尸体直接被跳过
```
命中列表里根本没有尸体，后面的 impact 特效自然也不会触发。

**修法**：
- 尸体**保留为合法目标**（不再 `continue`），但走单独分支：
  - 瞄准点改用尸体自己的 `NiAVObject::worldBound`（center + radius*0.8，下限 70），
    因为原来"躯干 = 坐标 +70"的假设对躺在地上的尸体会整个打空
  - 命中后**只出效果**：`CjbSpawnImpact`（血液粒子）+ 可选自绘粒子，然后 `return`，
    不再调用 `processHit` / `DoDamage`（对死人无意义，且避免多余的状态变更）
  - 日志打 `fire: corpse impact <名字> dist=..`

**顺带确认的事实**（来自这局日志）：手填 `HitData` 的伤害是**延迟一帧**落地的 ——
`hp 78.8 -> 65.2` 之后紧跟一条 `65.2 -> 65.2`，说明引擎把伤害结算放到下一次更新，
日志里的 before/after 会错位一次。不是掉血逻辑坏了。


### 20:06 尸体只冒烟不喷血：impact set 是按"材质"建索引的，取了第一条

日志实锤：
```
hit fx: impact particle 'Effects\ImpactEffects\ImpactArrowDirt01.nif'    ← 泥土效果
```

`BGSImpactDataSet::impactMap` 是 `BSTHashMap<const BGSMaterialType*, BGSImpactData*>`，
我图省事取了 `begin()` 的第一条 —— 也就是哈希序里碰巧在前的**泥土**条目。
活人身上不明显，是因为活着时引擎自己在 `processHit` 里出真正的血；尸体没有那条路径，就只剩我们这层烟尘。

**修法**：遍历整张表，优先选模型名含 `blood` / `flesh` / `meat` 的条目（原版箭头血肉效果就是这几种命名），
找不到才回落到第一条。选中的模型名会打进日志，下次一眼能确认。


### 20:13 倒地尸体打不出贴花：命中点在空中

贴花是**沿弹道方向投影到网格**的（`DECAL_CREATION_DATA.direction`），原点必须落在实体附近。
之前命中点算的是"射线到目标包围球**中心**的距离"（`bestT`）——
对站着的活人勉强能落在躯干内，对**已经倒地的尸体**，这个点悬在空中，投影自然什么都印不上。

**改动**：
1. 所有目标（活人 + 尸体）都用 `NiAVObject::worldBound`（center + radius）做球体相交，
   取**近侧交点**作为命中点：`t = -b - sqrt(b²-c)`，原点落在身体表面。
2. 贴花的投影节点从"actor 根节点"改为**离命中点最近的骨骼**（`CjbNearestBone`）：
   尸体的根节点在骨盆，从那里投影会打偏，骨骼节点才贴合倒地的姿态。
3. 球体半径改用 bound 的真实半径（原来活人固定 45、尸体固定 70），命中判定更准。


### 20:20 世界射线：尘土效果打到墙/地/物件上，顺带补上遮挡

用户要求：把"尘土飞扬"效果用到被击中的地面与物品上。

之前**根本没有世界射线** —— 只对 Actor 列表做球体测试，所以除了人以外的任何东西都不会被打中。
`TES::Pick` 需要完整 `bhkPickData` 且裸调用崩过（HANDOFF §2），所以改抄 AhShitRim 的做法：
**Havok 层的 `hkpWorld::CastRay`**（`Projectiles.cpp:504-550`），不需要 bhkPickData。

```cpp
auto* bhk = cell->GetbhkWorld(); auto* world = bhk->GetWorld1();
const float scale = RE::bhkWorld::GetWorldScale();
RE::hkpWorldRayCastInput input;
input.filterInfo.SetCollisionLayer(RE::COL_LAYER::kProjectile);
input.from/to = hkVector4(pos * scale, 0);
RE::BSReadLockGuard lock(bhk->worldLock);   // 必须加读锁
world->CastRay(input, output);
```

得到的收益一次三件：
1. **地表/物件命中** → 用原版弓（`Hunting Bow 0x00013985`）的 impact set 播放对应材质的尘土粒子 + 贴花
2. **遮挡**：墙比人近就判定为被挡，子弹停在墙上（HANDOFF §2 里"墙体遮挡未实现"这条顺带解决）
3. 日志：`fire: wall hit at N` / `fire: blocked by geometry at N (actor was at M)`

倒地尸体的血迹**仍未解决**：贴花投影对它无效（活人身上可以），推测引擎对死亡 actor 不走皮肤贴花那条路。
下一步候选：把血贴花投到尸体下方的地面，或改用血液 effect shader。


### 20:26 头盔/护甲被当成墙：射线命中要认"它属于谁"

用户报：打人身上的头盔/护甲位置 → 起扬尘、且**不掉血**。

原因：护甲、头盔、皮肤在 Havok 里都是挂在 actor 身上的 collidable。世界射线先命中它，
而我的"遮挡"判定只比较距离、没看命中物归属 → 判定为"被墙挡住"，于是只播地表尘土、不结算伤害。

**修法**：命中解析出 ref 后先判 `ref->As<RE::Actor>()`：
- 是 actor（护甲/头盔/皮肤） → 这**是身体命中**，直接用射线命中点作为受击点（比包围球表面更准），照常受伤/喷血
- 不是 actor 的静态物 → 才算遮挡；`blockDist` 只由静态物决定，球体搜索跳过"墙后的人"
- 只有静态物近于人才输出 `blocked by geometry`

**收益**：命中点从此来自真实网格（头盔/护甲/胸口都能区分），打击位置和贴花位置都更准。


### 20:30 地表扬尘改用"材质查表" + 尸体血印落到地面

**扬尘消失的原因**：世界射线是通的，但 impact data 取的是"弓的 impact set 里第一条"，
命中地表/墙面时这条未必是泥土条目（表是按材质索引的）。现在的做法：
命中时从 collidable 取材质（`hkpCollidable::GetShape()->userData` → `bhkShape::materialID` →
`BGSMaterialType::GetMaterialType`），再 `impactMap.find(material)` 精确取条目，取不到才回落第一条。
日志会打 `surface impact: material '<名字>' -> set 0x........`。

**尸体血印**：引擎的皮肤贴花对死亡 actor 不生效，所以改成**落到地面**：
从命中点向上 120、向下 400 发一条世界射线，命中地面就把血液贴花按地面法线贴上去
（`CjbBloodOnGround`，血液条目由 `CjbBloodImpactFromSet` 按模型名 blood/flesh/meat 挑选）。
日志：`blood decal: stamped on ground at (x y z)`。


### 20:35 枪口火焰/开火动画/换枪消失 = 客端又在第 9 帧停摆（看门狗抓到了）

这次不用猜，18:26 加的看门狗直接给出证据：
```
[20:31:38] WARNING guest stalled: frame counter stuck at 9 for 2015 ms
[20:33:39] WARNING guest stalled: frame counter stuck at 9 for 2016 ms
composited 3601 frames (guest 9)      ← 宿主一直在合成同一张旧帧
```
火焰、开火动画、换枪**全部是客端侧的**（`CjbApplyInput` / `PT_HUDFLASH` / `pad[5]`），
客端一停，这三样一起消失，而宿主还在画那张旧帧，所以画面看着"枪还在、就是不响应"。
这是历史性偶发（`guest.log` 47 次启动里有 19 次在早期停摆），本次连续两次命中。

**处置**：看门狗升级为**自愈** —— 检测到停摆超过 2 秒就杀掉并重启客端
（`CreateProcess` 以 `D:\Janimemod\ac` 为工作目录、参数 `ac_douze`），
限流：30 秒一次、整局最多 5 次。开关 `[Test] GuestRespawn`（默认 1）。
日志：`guest restart: relaunched ac_client.exe (attempt 1)`。

**待办**：这治的是症状。根因（客端渲染循环在第 9 帧停住）还没定位，
下一步应在客端加帧计数落盘 + `SDL_WINDOWEVENT` 记录，确认是不是窗口事件把主循环卡住。


### 20:37 打地面喷血：地表命中的 impact 条目取错了

用户观察：打地面是**喷血**，而且效果比打尸体还真实。

原因：地表用的是"原版弓"的 impact set（`Hunting Bow 0x00013985`）。弓的主要用途是射人，
它的表里**血肉条目排在最前**；而我按材质 `impactMap.find(material)` 查不到时（地形 collidable 的
`userData→bhkShape` 经常取不到材质）就回落到**第一条** → 于是地面吃了血肉条目，喷血。

**修法**：`CjbImpactForCollidable` 的回落逻辑改成"按模型名挑地表明条"：
先 `material` 精确匹配，再优先含 dirt / dust / stone / rock / gravel / wood 的条目，
并且**永远跳过** blood / flesh / meat。

同时（用户反馈那套血更好看）：**尸体的地面血印改用弓的血条**（`CjbBloodImpactFromSet(CjbSurfaceImpactSet())`），
取不到才回落到种族 impact set。


### 20:47 尸体：原生命中路径无效 → 改用 effect shader（"身上带血"）

实测：给尸体发一次 0 伤害的原生命中，**引擎完全不演**（`processHit` 对死亡 actor 直接跳过）。
手搓 `BSTempEffectParticle` 又确实是错的路径（位置靠猜、朝向只是弹道方向、和引擎那套差很远）。

查证到的事实（CommonLibSSE-NG 与其文档）：
- `BGSImpactManager::PlayImpactEffect(TESObjectREFR*, BGSImpactDataSet*, BSFixedString node, NiPoint3& dir, float len, bool applyNodeRotation, bool useNodeLocalRotation)`
  —— 参数是 `BSFixedString`（我们本地头写的是 `const char*`），且必须给**有效节点名**；之前调用无效果很可能就是这层没对上。
- `TESObjectREFR::ApplyEffectShader(TESEffectShader*, float duration, ...)` —— 引擎给"身上带血"走的接口。

**本轮做法**：运行时用 `TESDataHandler::GetFormArray<TESEffectShader>()` 遍历所有 effect shader，
按名字含 `blood` 挑一个（日志会把候选名全部打出来，最多 8 个），命中后
`target->ApplyEffectShader(shader, 2.5f)` —— 活人/尸体统一走这条，和存活状态无关。

日志（下一次运行就能确认）：
```
blood shader candidate: '<name>' 0x........     × 最多 8 条
blood shader: '<name>'
```
如果候选为空，说明原版 effect shader 命名里不含 "blood"，下一步改成按已知 form id 或
`TESEffectShader` 的 flags（`kUseBloodGeometry`）筛选。


### 21:10 尸体打不到的真正原因：地面比尸体更近，被当成"墙"了

日志：
```
fire: wall hit at 187 ()                                  ← 每发都被判成打墙
surface impact: material 'none' -> 'ImpactArrowWood.nif'   ← 打在近距离的木头上
blood shader: none found                                   ← 原版 effect shader 名字里没有 blood
```

**两个 bug**：
1. **尸体躺在地上，地面就在它前面**：世界射线先命中地面（187 单位），而尸体包围球中心在更远处，
   我的遮挡判断直接把人排除了 → 永远进不了 corpse 分支。修法：
   - 球体筛选放宽一个半径：`t > blockDist + radius` 才排除
   - 遮挡判定同样减掉半径：`worldDist + 4 < bestT - bestRadius` 才算"真被挡"
2. **shader 选择器**：原版没有任何 effect shader 名字含 "blood"（实测 `none found`）。
   改用数据标志位 `EffectShaderData::Flags::kUseBloodGeometry`（`TESEffectShader.h:47`，
   就是"绘制血液几何"的那一位）来挑，日志会把候选名和 `bloodGeom=1/0` 都打出来。


### 21:12 尸体分支终于进了，但血还是没有 —— 下一步靠日志点菜

修好可达性后日志出现 `fire: corpse impact Severio Pelagia dist=442`，说明 corpse 分支确实执行了。
剩下两处断点：

1. `blood shader: none found` —— 按 `kUseBloodGeometry` 筛不到任何 effect shader。
   本轮改成**把前 40 个 effect shader 的名字全部打进日志**（含 bloodGeom / skinOnly 两位），
   这样可以直接按名字挑，而不是继续猜标志位。
2. 地面血印没有日志 —— 说明 `CjbBloodOnGround` 在 `imp->decalTextureSet` 为空的判断处静默返回了。
   已加日志：`blood decal: impact data 0x........ has no decal texture set`。

同时给尸体加了一条**直接问引擎的路径**：
`BGSImpactManager::PlayImpactEffect(corpse, race->impactDataSet, 最近骨骼名, dir, 100, applyNodeRotation=true, useNodeLocalRotation=true)`
（之前传 false/false 且节点名可能不匹配）。日志会打 `corpse impact: PlayImpactEffect node='...' -> 1/0`，
返回 0 就代表引擎拒绝，返回 1 却看不到就说明是参数/节点问题。


---

## 2026-12-10 21:22 ✅ 命中反馈全部打通（里程碑，用户实测确认）

### 最终方案（可用）

| 目标 | 走什么 | 关键点 |
|---|---|---|
| 活人 | `processHit(target, HitData)` | `HitData::Create` 手填 totalDamage/physicalDamage/flags；地址从近战命中函数的 `CALL` 解析（AHShitRim `Shots.cpp:72-83`） |
| **尸体** | **同一行 `processHit`，但伤害必须是真实值（1 点）** | **0 伤害会被引擎整条忽略** —— 这是"尸体完全没反应"的真正原因 |
| 尸体喷血 | `BGSImpactManager::PlayImpactEffect(ref, race->impactDataSet, 最近骨骼名, dir, 100, true, true)` | 两个 rotation 参数**必须为 true**；末端骨骼（脚/小腿）会被拒，失败后重试 `NPC Spine1 [Spn1]` / `NPC Pelvis [Pelv]` |
| 地面血印 | `BGSDecalManager::ApplyDecal` + 从命中点向下 400 单位射线找地面 | 尸体皮肤不吃贴花，血落到地面 |
| 墙面/地面扬尘 | Havok `hkpWorld::CastRay` → `bhkShape::materialID` → `BGSMaterialType::GetMaterialType` → `impactMap.find` | 材质查不到时按模型名挑 dirt/dust/stone/wood，**永不选血肉条目** |
| 遮挡 | 静态物比人近 → 停在墙上 | `blockDist + radius` 容差，避免"躺地上的尸体被地面挡住" |

实测数据（21:19–21:21 那局）：尸体命中 198 次，`PlayImpactEffect -> 1` 180 次，
地面血印 198/198，活人命中 92 次，扬尘 50 次，客端停摆 0 次。

### 走过的死路（避免重走）

1. `Actor::DoDamage(float,Actor*,bool)` —— 只扣血，**不上报犯罪/敌意/受击反应**，赏金永远不来。
2. `Actor::HandleHealthDamage(attacker, dmg)` —— 本项目实测**不扣血**（`hp 75.0 -> 75.0`）。
3. `BGSImpactManager::PlayImpactEffect(...)` 传 `false,false` —— 返回 1 但**什么都不播**。
4. 用 effect shader 做"身上带血" —— 原版 effect shader **名字里没有 blood**，`kUseBloodGeometry` 一位也没人设，整条路是死的。
5. 手搓 `BSTempEffectParticle` —— 能做出来但**形状/朝向/位置都不像原版**，被用户否掉两次。只在原生路径不可用时兜底。
6. 贴花 `DECAL_CREATION_DATA` 的尺寸/旋转是未命名字段（`unk48`…`unkC0`），全填 0 时**能提交但看不见**；本版靠"地面血印"能出画面，尺寸字段仍未校准。

### 备份

`backup\2026-12-10_2122_hitfx-working\`（源码 + 部署产物 + 文档 + 还原脚本，63 文件 / 4.56 MB，SHA256 已核对）


### 21:31 开镜缩放（开关式）确认可用 + 备份

- 放大必须走 **Skyrim 的 FOV**（世界是 Skyrim 渲的，客端只画武器层；客端镜头冻结，放大它没有任何用）。
- 实现：`PlayerCamera::GetRuntimeData2().worldFOV / firstPersonFOV` 在 80 ↔ 25 之间切；
  **按右键的"按下边缘"翻转**（跟客端镜片开关一致，不是按住式）；换掉狙击槽位自动退出。
- 投影用的 `g_lastFov` 同步跟随，否则开镜后火花/弹着会偏移。
- 开关：`[Aim] ZoomFOV=25`、`ZoomWeaponOnly=1`。

**备份**：`backup\2026-12-10_2131_hitfx-scope\`（63 文件 / 4.57 MB，SHA256 核对通过：
plugin.cpp / glow.h / rendergl.cpp / CjBridge.dll / CjBridge.ini / ac_client.exe 全部 IDENTICAL）


### 21:42 手雷功能移除（按用户要求）

做了一版宿主手雷（抛物线 + Havok 射线碰撞 + 借原版 `BGSExplosion` 的粒子/音效 + 半径伤害 + 爆炸冲量），
但**视觉上无法和客端的手雷模型对齐**：

- 客端的手雷是 **AssaultCube 世界里的实体**，每帧走 `movebounceent() → intersectgeometry()`
  与 **AC 的地图**求交。AC 地图只在出生点周围被铲平 96 格，再远就是原始墙壁 ——
  于是手雷会撞上"看不见的 AC 墙"被挡/提前爆掉。
- 曾把本地手雷改成无碰撞的视觉曳光体（客端 `weapon.cpp`），但两条轨迹（AC 的初速 vs 宿主的
  `Speed/Gravity`）仍会逐渐分离，落点和爆点对不上。

用户决定放弃手雷。处置：
1. 宿主：**删除整套手雷实现**（`CjGrenade` / `CjbThrowGrenade` / `CjbTickGrenades` / `CjbExplode` / `CjbExplosionForm` / 每帧 tick / `[Grenade]` ini 读取）。
2. 手雷槽位（7）改为**惰性**：只打一行 `grenade slot: grenades are disabled`，不再像以前那样当成子弹做 hitscan 伤害。
3. 客端：`weapon.cpp` 的无碰撞补丁**已回滚**，回到原版 `movebounceent` 行为。
4. `CjBridge.ini` 里的 `[Grenade]` 段已删除。

部署：`CjBridge.dll` 21:42:16、`ac_client.exe` 21:42:20。


### 21:47 手雷从切枪里移除 + 狙击伤害补偿

**1. 切枪仍有手雷**：客端 `CjbApplyInput` 的滚轮循环会遍历 `player1->weapons[i]`
（包括 `GUN_GRENADE`），数字键也能直接选到 7。
修：循环里 `if(i == GUN_GRENADE) continue;`，数字键 `want != GUN_GRENADE`。

**2. 狙击伤害偏低**：日志实测 `dmg=246 ... hp 99.5 -> 38.0` —— **请求 246，实际落地 61.5（0.25×）**。
即手填 `HitData` 在这个运行环境里**仍然吃了难度倍率**（不是 AhShitRim 文档说的"不被倍率影响"）。
两处补偿：
- `kGunStats[5]` 狙击 246 → **400**（落地约 100，配合下面的全局补偿 → 400 实伤）
- `[Hit] DamageScale` 100 → **400**（把所有枪的"名义值"还原成作者本意，因为引擎统一按 0.25 结算）

日志现在会显示 `scale=4.00`，可以据此核对落地伤害。


---

## 2026-12-10 21:55 🏁 提交版冻结

- 手雷已从武器循环与数字键中移除（客端 `main.cpp`），宿主手雷实现已整体删除。
- 狙击伤害补偿：`kGunStats[5]` 246 → 400；`[Hit] DamageScale` 100 → **400**
  （实测手填 `HitData` 仍按 0.25 结算，日志证据：请求 246 → 落地 61.5）。
- **备份：`backup\2026-12-10_2155_submit\`**（64 文件 / 4.63 MB，SHA256 全部 IDENTICAL，
  含 `README.md`：功能清单、操作键位、部署路径、一键还原命令）。

交付状态：画面合成、输入、开火/换枪/开镜、命中反馈（活人/尸体/环境/遮挡/血印）、伤害平衡全部可用；
客端偶发停摆靠看门狗自愈，根因未定位。


### 22:15 "美化 mod 没生效"：启动器绕过了 Mod Organizer 的虚拟文件系统

排查结果：
- 这台机器用 **Mod Organizer 2**（`D:\Janimemod\tools\MO2\ModOrganizer.exe`，实例数据在
  `%LOCALAPPDATA%\ModOrganizer\Skyrim Special Edition`，mod 目录 `D:\MO2_Data\mods`）。
- 美化相关的 mod（CBBE / Diamond Skin CBBE / Northern Women / Modpocalypse NPCs / Iridum Eyes /
  Hvergelmir + Kalilies Brows / Bijin Warmaidens）**只存在于 MO2 的 mod 目录里**；
  真实 `Data\meshes\actors\character\FaceGenData` 是空的。
- 而 `launch_v2.cmd` 一直直接起 `skse64_loader.exe` → **绕过 MO2 的 VFS**，游戏只能看到真实 Data。
  ESP 因为曾被拷进 Data 所以"看起来加载了"，但**网格和贴图没有** → 脸/身体仍是原版。

**修改**：
1. `launch_v2.cmd` 改为经 MO2 启动：`ModOrganizer.exe -p Default "skse64_loader"`，
   保留找不到 MO2 时回落直接启动（旧脚本存为 `launch_v2.cmd.direct.bak`）。
2. MO2 会用自己的 **profile INI** 覆盖 `Documents\My Games\...`，所以把
   `profiles\Default\skyrimprefs.ini` 也改成和测试一致的显示设置（原文备份 `.bak_cjbridge`）：
   `iSize W=2560 / iSize H=1600 / bFull Screen=0 / bBorderless=1 / bGamepadEnable=0 / bMouseAcceleration=0`
   （原来是 1707×1067 的缩放值，直接跑会让合成窗口变小）。


### 22:25 把 CjBridge 变成 MO2 mod + 插件自己管客端生命周期

用户的启动习惯是 `C:\Users\11912\DeskBox\游戏\skse64_loader.lnk` → 它其实是
`ModOrganizer.exe "moshortcut://Skyrim Special Edition:skse64_loader"`，**本来就经过 MO2**。
之前美化失效，纯粹是因为我们的 `launch_v2.cmd` 直接起 loader 绕过了 VFS。

为了让"一个快捷方式就够"，做了两件事：

1. **打包成 MO2 mod**：`D:\MO2_Data\mods\CjBridge (FPS bridge)\SKSE\Plugins\`
   （CjBridge.dll / CjBridge.ini / CjBridge\flash.bmp + meta.ini），并在 profile 的 `modlist.txt`
   中以高优先级启用（`+CjBridge (FPS bridge)`）。同时真实 Data 里也保留一份，直连启动仍可用。
2. **客端生命周期交给插件**：`MessageHandler` 进入世界时 `CjbStartGuest()`（`CREATE_NO_WINDOW`），
   退出时 DllMain 里 `CjKillGuest()`；停摆看门狗也复用同一套启动逻辑。
   ini 新增：
   ```ini
   [Guest]
   AutoStart=1
   Dir=D:\Janimemod\ac
   Args=ac_douze
   ```

于是：**点原来的 `skse64_loader.lnk` 即可** —— MO2 挂载美化 mod，插件自己拉起客端，退出自动收尸。
`launch_v2.cmd` 仅作为备用（它现在也用 `moshortcut://`）。


### 23:10 与"实验室"类框架（SexLab / OStim / FlowerGirls）兼容

这类框架**没有 C++ API**，但它们至少各有一个常驻框架任务（framework quest）。
所以用 **quest 运行状态**作为可观测信号：

```cpp
遍历 TESDataHandler::GetFormArray<TESQuest>()，名字或 EditorID 含
sexlab / ostim / flowergirls → 记入候选
每帧：任一候选 IsRunning() → 场景模式
```

场景模式下桥让路（每帧检测，进出各打一条日志）：

| 行为 | 平时 | 场景中 |
|---|---|---|
| 玩家身体/手臂 | `CullNode(true)` 隐藏（第一人称） | **恢复可见**（`RestoreFusionView`） |
| 战斗控制 | 关闭原生挥砍 | 恢复原生 |
| 武器层合成 | 画 | **不画**（不遮挡演出） |
| 开火 | 正常 | 停 |
| 开镜 FOV | 生效 | 强制释放 |

开关：`[Compat] SceneAware=1`（0 = 完全忽略场景检测）。

日志：
`compat: scene quest '...' 0x........` / `compat: N scene framework quest(s)` /
`compat: scene active - bridge paused` / `compat: scene over - bridge resumed`。

部署到 `Data\SKSE\Plugins` 与 MO2 mod 目录（`D:\MO2_Data\mods\CjBridge (FPS bridge)`）两处。


### 23:30 自动场景检测失效（SexLab 的 quest 是常驻的）→ 改为 F8 手动暂停

日志证据：
```
compat: scene quest 'SexLab Framework' 0x08000D62
compat: scene quest 'SexLab Thread 00' ... Thread 14
scene active: 1   scene over: 0        ← 一旦加载就永久处于"场景中"
```

SexLab 的框架任务与 15 个 Thread 任务**常驻运行**，所以 `IsRunning()` 根本不是"正在演出"的信号。
后果：桥永久停在暂停态 → 玩家身体被恢复显示、武器层被隐藏/或与身体并存，第一人称彻底乱掉。

**改动**：
- `[Compat] SceneAware` 默认从 1 改为 **0**（自动检测保留但不启用，等遇到"进入才启动"的框架再开）。
- 新增 **F8 手动暂停**：`g_manualPause` 翻转 → 恢复玩家身体、隐藏武器层、停开火、释放开镜；
  再按一次恢复。日志 `compat: manual pause on/off (F8)`。

### 01:45 放弃 SexLab Defeat（实为 LE 构建，SE 无法运行）

逐项排除记录：

| 试验 | 结果 |
|---|---|
| Defeat 关闭 | 游戏正常 |
| Defeat 开启 + FNIS 未跑 | ucrtbase 0xc0000409 |
| Defeat 开启 + FNIS 跑完（1213 动画） | 同上，崩 |
| 摘掉 Defeat 的 LE 行为文件与列表，重生成 0_master | 同上，崩 |
| ESP 的 form 版本 43 → 44 | 同上，崩（01:44:58） |

结论：SexLab Defeat 5.1.0 / 5b3.2 等流传版本都是 2014 年的 LE 构建
（ESP form 43、行为文件 2014 年、脚本面向旧 Papyrus），SE 引擎不接受；
SexLab 本体正常（form 44）。

处理：modlist 与插件均关闭 Defeat，ESP 还原为原始 43。
SE 原生替代路线：OStim Standalone + ODefeat（Nexus 98163 / gamer-mods 388-1-0-14415）。

### 02:12 OStim Standalone + Fake OSA.esm + ODefeat 1.1 安装完成

背景：SexLab Defeat 全部流传版本都是 LE 构建（form 43 / 2014 行为文件），实测四次均崩，放弃。
改走 SE 原生的 OStim 路线。

| 组件 | 来源 | 校验 |
|---|---|---|
| OStim Standalone 7.5.2a | Nexus 98163 | formVer 44，masters: Skyrim.esm / HearthFires.esm，8932 文件 |
| Fake OSA.esm | Nexus 166937 | 56 字节空 ESM，formVer 44，无 masters —— 专为让 OSA 时代 addon 在 Standalone 下加载 |
| ODefeat 1.1 | gamer-mods 388-1-0-14415 | formVer 44，masters: Skyrim.esm / OSA.esm / OStim.esp |

加载顺序：官方 esm → SexLab.esm → OSA.esm → USSEP → … → OStim.esp → ODefeat.esp。
SexLab Defeat 保持关闭；SexLab 本体与 OStim 并存。

### 03:39 启动问题真正的根因：硬件强制堆栈保护（Hardware-enforced Stack Protection）

现象：MO2 启动任何程序都 `Error 5 ERROR_ACCESS_DENIED`（`hooked: yes`），
连 `SkyrimSE.exe` 本体也失败；直接双击 `skse64_loader.exe` 却正常。
杀软已排除（Defender 实时防护本来就是关的，McAfee 只剩 WebAdvisor）、
ACL 正常、无 MOTW、重启无效。

根因见 MO2 官方 Wiki：Hardware-enforced Stack Protection（Intel CET / AMD Shadow Stacks）
会阻止可执行文件通过 USVFS 运行，表现为注入时拒绝访问。

修复（需管理员）：
设置 → 应用 → 已安装的应用 → Windows 安全中心
→ 应用和浏览器控制 → 漏洞利用保护设置 → 程序设置
→ 添加 `skse64_loader.exe` 与 `SkyrimSE.exe`
→ 硬件强制堆栈保护：勾选「替代系统设置」，设为 **关闭**

等效 PowerShell（管理员）：
`Set-ProcessMitigation -Name "<路径>\skse64_loader.exe" -Disable UserShadowStack`
同样对 `SkyrimSE.exe` 做一次。

修复后 MO2 正常启动，SkyrimSE 进程存活、skse64.log 持续增长（4481 → 7852 字节）。
### 08:40 R 键改为「枪战 / 空手第三人称」模式切换

需求：彻底禁用原版武器；R 键在两套模式间切换。

| 模式 | 相机 | 身体 | 武器层 | 开火 | 原版武器 |
|---|---|---|---|---|---|
| 枪战（默认） | 强制第一人称 | 两套节点都剔除 | 绘制 | 生效 | 每帧强制收刀 |
| 空手 | **强制第三人称**（第一人称被锁） | 第三人称可见、第一人称剔除 | 不绘制 | 不生效 | 每帧强制收刀 |

实现要点：
- `g_gunMode` 由 `GetAsyncKeyState('R')` 的上升沿翻转（键盘钩子在本机不投递按键，早已改为轮询）
- 空手模式下每帧 `ForceThirdPerson()`，所以玩家无法切回第一人称看到原版手臂
- 两套模式都每帧检查 `IsWeaponDrawn()` 为真就 `DrawWeaponMagicHands(false)`，从源头禁掉原版拔刀
- 空手模式下同时释放开镜 FOV（`CjbApplyScopeZoom(..., g_gunMode)`）
- 武器层合成与开火判定都加了 `g_gunMode` 条件
- F8（场景暂停）优先级高于模式：场景进行中仍完全让路

日志：`mode: gun - first person, weapon layer on, trigger live (R)` /
`mode: unarmed - third person only, body visible (R)`
### 09:05 修「视角拉回时闪一下」

原因：`ApplyFusionView()` 每帧调用 `ForceFirstPerson()`（只要 `IsInThirdPerson()` 为真）。
相机切换有过渡期，这期间状态读数仍然是“第三人称”，于是同一帧序列里被**反复强制**，
一次切换变成连续几次状态重建 —— 表现就是闪。

另外原顺序是“先切相机、下一帧才剔除模型”，切换那一帧会出现原版手臂。

改法：
1. 新增 `CjbEnsureCamera(bool)`：只有相机真的处于错误状态才切换，且**400ms 冷却**内不重复调用
2. 顺序反过来：先 `CullNode` 隐藏两套模型 / 先恢复身体，**再**切相机，切换落在一张干净的画面上
3. 日志：`camera: forced first person` / `camera: forced third person`，可据此确认是否还在反复触发
### 21:34 按键重排：F8 枪战 / R 归还原版 / 只锁枪战的第一人称

| 按键 | 作用 |
|---|---|
| **F8** | 枪战模式开/关（第一人称锁死、隐藏自身、绘制武器层、扳机生效） |
| **R** | **交还原版**：抽取/收起玩家自己的武器（钩子不再吞键，模式切换也不再占用） |
| **F9** | 场景让路（原 F8 的 SexLab 兼容暂停） |

相机：**只有枪战模式强制第一人称**。退出枪战即恢复原生视图 —— 不再强制第三人称，
第一/第三人称都由玩家自己决定，第一人称模型也不再被剔除（新增 `RestoreVanillaView()` 同时
恢复第三人称与第一人称两套节点）。

原版武器：只在枪战模式每帧卸下；其余时间不动玩家装备，R 拔刀正常。
## 2026-12-13 01:20 枪战视角逻辑定稿（可用状态，已备份）

备份：`backup\2026-12-13_0123_working\`（源码 + DLL + ini + MO2 配置文件 + 客端 exe）

### 最终状态机（CjbUpdateViewMode，每帧重算，不做边沿触发）

```
gunWantsView = ManagePlayer && !scene && gunMode

枪战: 相机在第三人称 -> 任务队列 ForceFirstPerson（400ms 节流，渲染钩子里直接调无效）
      隐藏原版手臂   -> Game.ShowFirstPersonGeometry(false)，1 秒断言一次
      收起武器       -> DrawWeaponMagicHands(false)（只收刀不卸装备）
      关闭战斗控制   -> SetFightingControls(false)，否则左键挥砍带动镜头位移
自由: 第一人称 -> ShowFirstPersonGeometry(true)；第三人称 -> 完全不碰
      SetFightingControls(true)
```

### 踩过的坑（勿重犯）

1. `CullNode(true/false)` 是引擎可见性标志，**设了就回不来** → 第一人称手臂永久消失 / 第三人称冒出手
2. `local.scale = 0` 对第一人称骨架无效（那两只手不来自 Get3D(true) 根节点）
3. 在 `HookUIStart` 里直接 `PushCameraState`/`ForceFirstPerson` **被引擎忽略** → 必须走 `SKSE::GetTaskInterface()->AddTask`
4. `IsInFirstPerson()/IsInThirdPerson()` 只匹配单一枚举值，**瞄准 kIronSights(4) 与过渡 kPCTransition(6) 两者都返回 false** → 用 `IsCurrentState(kThirdPerson, kVRThirdPerson)` 精确比对
5. `MakeFunctionArguments(!a_show)` 曾把“隐藏”发成“显示”，导致整个功能表现为反的
6. F8 曾在键盘钩子和每帧轮询里**各处理一次** → 一次按键翻两次 = 模式看起来卡死；钩子只保留 R 拦截
7. `ManagePlayer=0` 必须在**所有**相机/模型/装备分支上生效；曾因某个 guard 丢失导致开关形同虚设
8. 行为文件（0_master.hkx）被手工塞进 Data 会污染动画图，必须用 FNIS 按当前 mod 列表生成