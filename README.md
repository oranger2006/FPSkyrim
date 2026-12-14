# FPS Gun Mode — Skyrim SE × AssaultCube 第一人称枪战桥

> 给《上古卷轴5：天际 特别版》加一套第一人称枪械手感：武器层由 AssaultCube 的渲染器绘制，
> 通过共享内存把画面送进 Skyrim 的 D3D11 管线，在最合适的时机合成到屏幕上。
> 世界的几何、光照、NPC 仍由 Skyrim 负责 —— 客端只画"手里的枪"。

---

## 2026-12-14 可用版本归档

本机环境为 Skyrim SE 1.6.1170。玩家确认自由模式下可以正常拔刀，曾在刚读档时遇到短暂无响应，游玩片刻后恢复。F8 切换枪战模式，自由模式沿用 Skyrim 的拔刀键（默认 R）。

解压运行包后，将 `FPS Gun Mode` 放入 MO2 的 `mods` 目录并启用，将 `ac` 放到 `D:\Janimemod\ac`。如移动客端位置，请同步修改 `SKSE\Plugins\CjBridge.ini` 的 `[Guest] Dir`。通过 MO2 启动 SKSE。宿主 DLL 的 SHA-256 前 12 位为 `05189444c585`，完整文件校验值见包内 `SHA256SUMS.txt`。

对话开火拦截已在工作区源码中回退。空中弹点的射线重试和 `shot: source=` 诊断属于后续源码修改，归档 DLL 使用玩家确认可用的部署构建。

## 1. 它到底做了什么

    +-----------------------------+        +------------------------------+
    |  Skyrim SE (D3D11)          |        |  AssaultCube (OpenGL, 改)     |
    |                             |        |  无窗口运行                    |
    |  · 世界/光照/NPC/物理        |        |  · 只渲染武器层（世界不画）      |
    |  · Havok 射线命中判定        |        |  · 每帧渲染到自己的 RGBA8 FBO   |
    |  · 伤害结算                  |        |  · 枪口火焰/抛壳/后坐          |
    |                             |        +--------------+---------------+
    |  +-----------------------+  |                       |
    |  | 全屏三角形 + 纹理采样   |<-+--- 共享内存 Local\CJBRIDGE_v1 ---+
    |  | alpha 混合叠加          |  |   30 Hz 帧 + 相机 + 输入位
    |  +-----------------------+  |                       |
    +-----------------------------+        相机/输入双向   +

**分工原则**：谁擅长什么就交给谁。Skyrim 的世界是真的（光照、阴影、材质、AI），
AssaultCube 的第一人称武器手感是现成的（后坐、晃动、换弹、抛壳）。

---

## 2. 图形学：画面是怎么进到 Skyrim 里的

### 2.1 为什么客端必须渲染到自己的 FBO

窗口的后备缓冲（default framebuffer）在很多驱动上**没有可用的 alpha 通道**：
即使把背景清成 (0,0,0,0)，读回来仍然是 A=255。这样宿主拿到的就是一块
**不透明的黑方块**，武器层根本贴不上去。

所以客端必须：

    glBindFramebuffer(GL_FRAMEBUFFER, cjFBO);   // RGBA8 离屏缓冲
    glViewport(0, 0, 1280, 800);
    glClearColor(0, 0, 0, 0);                   // 真·透明
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

**知识点**：颜色缓冲区是否有 alpha、以及混合是否真的写入 alpha，
取决于内部格式（GL_RGBA8）与混合方程对 alpha 的处理。
默认帧缓冲的 alpha 位深常在窗口创建时被丢弃，不可依赖。

### 2.2 合成方式：alpha，不是色键

早期方案是**色键抠像**（把纯黑当透明）。它必然失败，原因很基础：

> 模型边缘的抗锯齿是**颜色与背景的混色**，黑背景会把每个像素往黑色拉。
> 按"接近黑"去抠，边缘就会留下**半透明的黑色粉边**（暗色光晕）。

正解是让客端输出真正的 alpha，宿主做 over 合成：

    结果色 = 源色 × src.a + 目标色 × (1 - src.a)

对应 D3D11 混合状态：

    SrcBlend       = D3D11_BLEND_SRC_ALPHA;
    DestBlend      = D3D11_BLEND_INV_SRC_ALPHA;
    SrcBlendAlpha  = D3D11_BLEND_ONE;
    DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;

**知识点（预乘 alpha）**：如果源纹理已经把颜色乘过 alpha（premultiplied），
混合应改成 ONE / INV_SRC_ALPHA，否则暗部会被乘两次而发灰。
枪口火焰贴图就是预乘的（见 2.3）。

### 2.3 枪口火焰：把黑底烘进 alpha

原版 AC 的火焰贴图是 24bpp（无 alpha）的 muzzleflash.jpg，
采样出来 a 恒为 1 → 整个四边形（含纯黑部分）都被当作不透明写入。

处理方式：离线把亮度写进 alpha 通道，输出 **32bpp BMP + BITMAPV4HEADER + BI_BITFIELDS**：

    A = max(R, G, B)     黑 → A=0，亮 → A≈1
    RGB 保持不变          over-black 前提下 RGB 本身就是"光叠在黑上"= 预乘

**知识点**：
1. 只写 32bpp 但用 BI_RGB 头，GDI+ 会按 24bpp 解码，alpha 直接丢失 → 必须 V4 头 + 显式掩码。
2. A=L 比硬阈值好：硬阈值（smoothstep）会在火焰边缘留下可见的阶梯。
3. 预乘纹理配 ONE / INV_SRC_ALPHA，非预乘配 SRC_ALPHA / INV_SRC_ALPHA，两者不能混用。

### 2.4 深度：为什么不能直接比较两个引擎的深度值

客端导出的是**归一化 GL 深度**（gl_FragCoord.z），它在透视投影下是**非线性的**：

    z_ndc = (f+n)/(f-n) + (2fn)/((f-n)·z_view)      n=近平面, f=远平面

近距离占了绝大部分精度，远距离几乎全挤在 1.0 附近。
**绝不能**拿客端深度和 Skyrim 深度直接比大小 —— 必须先用各自投影矩阵
还原成**线性视空间深度**（或直接用世界空间距离）。

> 这也是为什么"子弹打在空气里"这类 bug 往往不是深度问题，而是**射线本身**
> 命中了无主的碰撞体（见 §6）。

### 2.5 投影与 FOV：两套引擎的相机要对齐

Skyrim 的世界由它自己渲染，客端只画武器层，所以：

- 客端**不需要**匹配 Skyrim 的世界 FOV（世界不是它画的）
- 但武器在屏幕上的**大小和位置**必须跟视场一致，否则开镜、拉近时会飘

开镜走的是 **Skyrim 自己的 FOV**：

    auto& cam = RE::PlayerCamera::GetSingleton()->GetRuntimeData2();
    cam.worldFOV       = 80.0f;   // 常态
    cam.firstPersonFOV = 80.0f;
    // 开镜时切到 ZoomFOV（默认 25）

**知识点**：FOV 有横向/纵向之分，不同引擎默认解释不同。
AC 用的是纵向 FOV，Skyrim 的 worldFOV 也按纵向解释（配合 16:9 视口）。
混用时必须确认"这个数字是垂直还是水平"，否则换分辨率就会变形。

### 2.6 在 D3D11 里画一层全屏覆盖物：状态必须完整保存/恢复

宿主在 MenuManagerDrawInterfaceStart 里插入自己的绘制。
这个位置是 **3D 场景之后、UI 之前** —— 覆盖物会盖住世界但被 HUD 盖住，是正确的层级。

D3D11 是**状态机**，画完必须把这些全部还原，否则下一帧游戏会黑屏或错乱：

| 状态 | 为什么必须恢复 |
|---|---|
| IASetInputLayout / IASetPrimitiveTopology | 游戏下一帧画自己的几何会崩 |
| VSSetShader / PSSetShader | 否则游戏用你的着色器画世界 |
| PSSetShaderResources / PSSetSamplers | SRV 泄漏会触发 D3D 警告甚至黑屏 |
| RSSetViewports / RSSetState | 我们改过视口做居中 inset |
| OMSetBlendState / OMSetDepthStencilState | 混合/深度状态残留会污染游戏渲染 |

**知识点**：D3D11 的 device context 是有状态的，不是每次绘制自带全部参数。
覆盖层类插件最常见的崩溃/黑屏都来自这里（历史上"画准星导致黑屏"就是这个原因）。

全屏覆盖用**一个三角形**而不是两个三角形组成的四边形：
三角形能保证屏幕空间的无缝覆盖，避免对角线接缝处的重复着色。

### 2.7 传输通道：CPU 回读 vs GPU 共享纹理

当前实现是**共享内存 + glReadPixels**：

    1280×800 × 4 B = 4.1 MB / 帧
    30 Hz          ≈ 123 MB/s

代价有两层：

1. **带宽**：每帧一次 GPU→CPU 回读 + 一次 CPU→GPU 上传，等于画面走了一个来回。
2. **延迟**：glReadPixels 是**同步操作**，会把 GPU 管线排空（stall），
   实测 2560×1600 时客端只剩 24 fps。

理论上更优的路径是 **WGL_NV_DX_interop2**：让 D3D11 直接打开一张共享纹理
（ID3D11Texture2D 带 D3D11_RESOURCE_MISC_SHARED_NTHANDLE），
客端在自己的 GL 上下文里直接渲染到这张纹理，**完全不走 CPU**。
本机探针（probe_interop.exe）已全项 PASS，属于后续优化项。

### 2.8 帧率与手感

- 客端导出 **30 Hz**，Skyrim 通常 60 fps → 武器层会出现轻微顿挫（judder）
- 缓解手段：导出侧限流（避免无谓开销）+ 宿主侧保持上一帧（不做插值，插值会带来鬼影）
- 真正的解法是 2.7 的 GPU 直连 + 60 Hz 导出

---

## 3. 数据协议（共享内存 Local\CJBRIDGE_v1）

    struct BridgeHeader {
        uint32_t magic;        // 0x4A42434A
        uint32_t frameCount;   // 客端每帧自增
        float    camPos[3];    // 宿主 → 客端 相机位置
        float    camRot[3];    // 宿主 → 客端 朝向（单位向量）
        uint32_t pad[8];       // 控制位
        // 后面跟 1280×800 RGBA8 帧数据
    };

| 位 | 方向 | 含义 |
|---|---|---|
| pad[1] & 1 | 宿主→客端 | 开火（按住 = 连发） |
| pad[1] & 2 | 宿主→客端 | 右键 / 开镜 |
| pad[2] | 客端→宿主 | 当前武器槽（0–8） |
| pad[3] | 宿主→客端 | 滚轮累计（高 16 位下滚、低 16 位上滚） |
| pad[5] | 宿主→客端 | 请求切换到的武器槽 |

---

## 4. 输入

| 按键 | 作用 |
|---|---|
| **F8** | 枪战模式 开 / 关 |
| **F9** | 场景让路（SexLab 之类的脚本场景） |
| **R** | 原版抽拔武器（枪战模式下被拦截） |
| **左键 / 右键** | 枪战模式：开火 / 开镜 |
| **滚轮 / 1–9** | 枪战模式切枪 |
| **F10** | 导出玩家模型节点树（排障用） |

实现要点：

- **鼠标按键靠轮询**（GetAsyncKeyState）：这台机器的低层鼠标钩子只投递滚轮不投递按键
- **键盘全部靠轮询**，同理（键盘钩子收不到按键）
- 视角由插件用状态机维护，见 §5

---

## 5. 视角状态机（踩坑最多的地方）

    gunWantsView = ManagePlayer && 非场景 && 枪战模式

    枪战: 相机不在第一人称 → 任务队列 ForceFirstPerson（400ms 节流）
          隐藏原版手臂     → Game.ShowFirstPersonGeometry(false)，每秒断言一次
          收起武器         → DrawWeaponMagicHands(false)（只收刀不卸装备）
          关闭战斗控制     → SetFightingControls(false)，否则左键挥砍带动镜头位移
    自由: 第一人称 → ShowFirstPersonGeometry(true)
          第三人称 → 完全不碰
          SetFightingControls(true)

**必须记住的四条**（都是血泪教训）：

1. CullNode(true/false) 是**引擎自己的可见性标志**，设了就回不来
   → 第一人称手臂永久消失 / 第三人称冒出两只手。不要用它做隐藏。
2. 在渲染钩子里直接 PushCameraState / ForceFirstPerson **会被引擎忽略**，
   必须 SKSE::GetTaskInterface()->AddTask(...) 投递到游戏任务队列。
3. IsInFirstPerson() / IsInThirdPerson() 只匹配**单一枚举值**，
   瞄准（kIronSights=4）与过渡（kPCTransition=6）**两者都返回 false**
   → 用 IsCurrentState(kThirdPerson, kVRThirdPerson) 精确比对。
4. Game.ShowFirstPersonGeometry(bool) 是**引擎官方**的手臂开关，
   但它是全局的，且在玩家未加载时调用会崩 → 只在"在世界内 + 模式切换"时调用。

---

## 6. 命中与伤害

    开火 → 宿主从相机发出 Havok 射线（COL_LAYER::kProjectile）
         → 取最近命中点（跳过无 ref、无材质的"幽灵碰撞体"）
         → 遍历 ProcessLists 里的角色，按到射线的距离判定是否命中
         → 命中：原生 processHit 结算伤害（DamageScale 缩放）
         → 表面：按材质播 impact 粒子

- **不要**用 HandleHealthDamage 直接扣血（会绕过护甲/抗性）
- 表面材质在本机大量返回 none → 需要按 ref 类型/默认材质兜底
- 天空/边界存在**无主 Collidable**（有碰撞、无 ref、无材质），必须跳过，
  否则子弹会在半空中炸出尘土

---

## 7. 安装

1. 把 SKSE\Plugins\CjBridge.dll 与 CjBridge.ini 放进 MO2 的 mod 目录
   （本机部署位置：D:\MO2_Data\mods\FPS Gun Mode\）
2. 客端 ac_client.exe 放在 D:\Janimemod\ac\
3. 用 SKSE 启动器启动；插件会自动拉起客端（[Guest] AutoStart=1）
4. 依赖 SKSE 2.2.x + Address Library

---

## 8. 配置（CjBridge.ini）

    [View]
    ManagePlayer=1      ; 1=允许接管视角/手臂/武器；0=完全不碰玩家（出问题先设 0）
    StartGunMode=0      ; 1=进游戏直接进枪战模式

    [Aim]
    Log=1
    KillDrift=0
    ZoomFOV=25          ; 开镜 FOV（Skyrim worldFOV，80 → 25）
    ZoomWeaponOnly=1    ; 只有狙击枪能开镜

    [Hit]
    DamageScale=200     ; 全局伤害倍率（200 = 名义伤害 ×0.5 落地）

    [Guest]
    AutoStart=1

**排障第一招**：把 ManagePlayer 设成 0，插件就只剩"画武器层 + 开枪 + 命中"，
绝不碰角色模型和相机。设 0 后一切正常 → 问题一定在接管逻辑里。

---

## 9. 构建

    :: 宿主插件（C++23 / CommonLibSSE-NG）
    cd D:\Janimemod\CjBridge
    cmake --build build --config Release
    :: 产物 build\Release\CjBridge.dll → Data\SKSE\Plugins 与 MO2 mod 目录

    :: 客端（VS2022，Win32）
    msbuild D:\Janimemod\_ref\ac\AC-master\source\vcpp\assaultcube.sln ^
            /p:Configuration=Release /p:Platform=Win32 /p:PlatformToolset=v143

---

## 10. 日志与排障

| 文件 | 内容 |
|---|---|
| D:\Janimemod\CjBridge\cjbridge.log | 宿主：模式切换、相机、命中、合成帧数 |
| D:\Janimemod\CjBridge\guest.log | 客端：FBO 尺寸、导出、错误 |
| docs\DEVLOG-COMPILED.md | 完整开发日志（含每个坑的分析） |

常见症状 → 排查方向：

| 症状 | 先看 |
|---|---|
| 手臂消失 / 第三人称多两只手 | ManagePlayer、ShowFirstPersonGeometry 调用日志 |
| 枪战视角切不过去 | 日志里有没有 camera: queued first-person switch |
| 空中爆尘土 | 射线命中的是不是无 ref 的 Collidable |
| 黑屏 | 覆盖层绘制的 D3D11 状态是否恢复完整 |
| 武器层顿挫 | 客端导出帧率（30 Hz）与宿主帧率不匹配 |

---

## 11. 目录结构

    CjBridge/
    ├─ skyrim/             宿主插件源码
    │  ├─ plugin.cpp       主逻辑（钩子/合成/输入/命中/视角状态机）
    │  ├─ gunrender.h      武器层合成（D3D11 全屏三角形）
    │  ├─ flashfx.h        枪口火焰贴图（32bpp BMP + alpha keying）
    │  ├─ crosshair.h      准星
    │  ├─ glow.h           命中火花/光晕
    │  ├─ skinsys.h        皮肤/材质覆盖
    │  ├─ viewmodel.h      武器层视图参数
    │  └─ viewmodel_inject.h
    ├─ docs/               设计文档与开发日志
    ├─ backup/             各阶段可回滚快照
    └─ build/              CMake 产物

---

## 12. 致谢

- 客端基于 **AssaultCube**（Cube 引擎，GPL）
- 宿主基于 **CommonLibSSE-NG**
- 钩子 ID 参考 **CommunityShaders**（MenuManagerDrawInterfaceStart）
