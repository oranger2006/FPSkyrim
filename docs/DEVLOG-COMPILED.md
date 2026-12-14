# 开发日志（综合版）— FPS Gun Mode / CjBridge

> 本文把"逐条追加"的 DEVLOG.md 整理成可通读的工程日志：每个阶段做了什么、
> 卡在哪里、图形学上为什么、最后怎么解决。末尾附图形学专题与关键参数表。
> 时间跨度：2026-12-10 → 2026-12-13。

---

## 0. 目标与边界

**目标**：在 Skyrim SE 里获得真正的第一人称枪械手感 —— 后坐、晃动、换弹、抛壳、枪口火焰。

**边界**（整个项目最重要的设计决定）：

| 归 Skyrim | 归客端（AssaultCube） |
|---|---|
| 世界几何、材质、光照、阴影 | 第一人称武器模型 |
| NPC、AI、物理、Havok | 武器动画、后坐、抛壳、火焰 |
| 伤害结算、护甲抗性 | 准星扩散、开镜遮罩 |
| 相机（视角状态机） | 客端自己的渲染管线 |

一句话：**客端只画"手里的枪"，世界一个像素都不画。**

---

## 阶段 1：把客端画面搬进 Skyrim（12-10）

### 做法

客端无窗口运行（SDL_WINDOW_HIDDEN），渲染到自己的 FBO，帧末 glReadPixels
导出到共享内存 Local\CJBRIDGE_v1；宿主在 D3D11 里画一个全屏三角形采样它。

### 踩坑：画面被拉伸

导出 640×360，宿主却按整屏绘制 → 横向拉伸。
根因是**导出尺寸与合成视口不一致**，与投影无关。
修法：客端固定 1280×720，宿主用同一组常量，视口按比例做居中 inset。

**图形学**：全屏三角形/四边形的 UV 是 0..1，若纹素长宽比 ≠ 屏幕长宽比，
必须靠视口（或 UV 缩放）修正，否则就是各向异性拉伸。

### 踩坑：窗口帧缓冲没有 alpha

早期直接从窗口读像素，背景清成黑色 → 得到不透明黑底。
**知识点**：默认帧缓冲的 alpha 位深常在创建窗口时被丢弃，
"清成透明"在窗口缓冲上根本不成立。必须自建 RGBA8 FBO。

---

## 阶段 2：色键抠像失败 → 改用 alpha 通道（12-10 18:10）

### 现象

武器层周围一圈粉色/暗色边（光晕）。

### 分析（关键）

色键（把接近黑的像素当透明）必然失败：

- 模型边缘的**抗锯齿是颜色与背景的混色**，黑背景会把边缘往黑拉
- 抠像之后这些"半黑"像素变成半透明黑 → 叠在明亮世界上就是暗边

**正确做法**：让客端输出真实 alpha，宿主做 over 合成：

    结果色 = 源色 × src.a + 目标色 × (1 − src.a)

### 枪口火焰的黑底（同日晚些）

原版贴图是 24bpp JPEG，采样出来 a 恒为 1 → 整个四边形（含纯黑部分）不透明写入，
宿主那边就看到一个黑方块。

修法：离线把亮度烘进 alpha，输出 32bpp BMP：

    A = max(R, G, B)       黑 → 0，亮 → 1
    RGB 不变               over-black 前提下 RGB 本身是预乘色

**两个坑**：

1. 只写 32bpp 但用 BI_RGB 头 → GDI+ 按 24bpp 解码，alpha 丢失。
   必须 BITMAPV4HEADER + BI_BITFIELDS（显式 BGRA 掩码）。
2. 预乘纹理必须配 ONE / INV_SRC_ALPHA；配 SRC_ALPHA / INV_SRC_ALPHA 会把颜色乘两次 → 发灰。

---

## 阶段 3：在哪儿合成（层级与状态）

### 位置选择

在 MenuManagerDrawInterfaceStart 处插入绘制 —— 这个时机是 **3D 场景之后、UI 之前**：

    世界渲染 → [我们的武器层] → HUD/菜单 → Present

若放在 Present 里，HUD 会被武器层盖住；若放在 3D 之前，武器层会被世界覆盖。

### D3D11 状态必须完整恢复

D3D11 的 device context 是**状态机**。覆盖层画完必须还原：

| 状态 | 漏了会怎样 |
|---|---|
| InputLayout / Topology | 游戏下一帧几何崩 |
| VS / PS Shader | 游戏用你的着色器画世界 |
| ShaderResources / Samplers | SRV 泄漏、黑屏 |
| Viewport / Rasterizer | 视口残留 |
| Blend / DepthStencil | 混合状态污染 |

历史上"画准星导致黑屏"就是没做完整恢复。

**细节**：全屏覆盖用一个三角形（不是两个三角形拼的四边形），
避免对角线接缝上的重复着色与精度问题。

---

## 阶段 4：输入（12-11 之前）

### 现象

- 鼠标移动能传，但键盘完全不响应
- 后续发现低层鼠标钩子**只投递滚轮，不投递按键**

### 结论

放弃低层钩子做输入，改成**每帧轮询** GetAsyncKeyState：

- 键盘：F8 / F9 / R / 1–9 全部轮询
- 鼠标：左键、右键轮询；**滚轮仍然用钩子**（只有它能拿到增量）

**教训**：钩子装上成功 ≠ 能收到事件。
先做最小探针验证事件是否到达，再写业务逻辑。

### 重复处理的坑

F8 曾在钩子和轮询里各处理一次 → 一次按键翻两次 = 模式看起来卡死。
所有按键只能有**一个**处理点。

---

## 阶段 5：开镜（12-11）

### 决策

放大必须走 **Skyrim 的 worldFOV**，不能放大客端镜头 ——
世界里的一切是 Skyrim 画的，放大客端看不到任何世界变化。

    worldFOV / firstPersonFOV:  80  ←→  25（ZoomFOV）

**图形学**：FOV 降低 = 视角变窄 = 画面被拉近。
投影矩阵里 fov 直接决定焦距项（1/tan(fov/2)），
所以改 FOV 比改相机位置更接近真实的光学变焦。

---

## 阶段 6：命中判定

### 设计

不用 HandleHealthDamage（会绕过护甲/抗性），改用原生 processHit：

    相机 → Havok 射线（COL_LAYER::kProjectile）
         → 最近命中点（过滤幽灵碰撞体）
         → 角色按"到射线的距离 < 半径"判定
         → processHit 结算

### 坑：子弹在空中爆尘土

日志：

    fire: wall hit at 1005 ()
    surface impact: material 'none' -> 0x000193B3

括号为空表示**没有 ref**（不属于任何对象），material none 表示无材质。

**结论**：Skyrim 世界存在大量无主碰撞体（cell 边界、触发器体积、不可见阻挡墙）。
有碰撞、无模型、无材质。CastRay 只返回第一个命中，子弹就停在那里 → 半空爆尘土。

修法：先试"无 ref 且无材质才跳"，发现真实表面也报 material none，
于是改成**只跳过无 ref 的**（真实表面至少挂在 ref 上），最多跳 2 次。

---

## 阶段 7：视角状态机（12-12 → 12-13，本项目最痛的部分）

### 7.1 第一版：每帧强制第一人称 → 闪屏

    每帧: if (IsInThirdPerson()) ForceFirstPerson();

问题：相机切换有过渡期，过渡期间 IsInThirdPerson() 仍为 true →
同一个切换被连续强制几十次，引擎反复重建第一人称模型 → 屏幕闪烁。

修法：加 400ms 冷却 + 只在真的处于错误状态时切换。

### 7.2 第二版：PushCameraState → 完全无效

日志：

    camera: pushed first person
    camera: force fallback first person
    camera: force fallback first person

**根因**：这些调用发生在渲染/UI 钩子里，引擎在这个时机**不处理相机状态切换**。

修法：投递到游戏任务队列：

    SKSE::GetTaskInterface()->AddTask([]{
        RE::PlayerCamera::GetSingleton()->ForceFirstPerson();
    });

这是项目中**唯一**真正生效的相机切换路径。

### 7.3 第三版：CullNode 隐藏模型 → 模型永久损坏

    third->CullNode(true);   first->CullNode(true);

**CullNode 是引擎自己的可见性标志**，设成隐藏之后引擎**不会**替我们恢复：

- 第一人称：手臂永久消失
- 第三人称：冒出"两只手"

这就是"巨手"和"没手臂"的真正原因。

### 7.4 第四版：local.scale = 0 → 无效

缩放对某些节点不生效（那两只手不是 Get3D(true) 根节点渲染的）。
F10 节点树导出的证据：

    dump[3rd]: skeleton.nif scale=1.03 culled=0 kids=8
    dump[1st]: skeleton.nif scale=1.00 culled=0 kids=3    ← culled=0，没被隐藏

### 7.5 正解：引擎官方的手臂开关

查 CK Wiki / Papyrus Index：Game.ShowFirstPersonGeometry(bool) 是官方原生函数，
作用就是"显示/隐藏玩家第一人称几何体"。

    vm->DispatchStaticCall("Game", "ShowFirstPersonGeometry", args, callback);

要点：

1. **参数不能写反**（曾写成 MakeFunctionArguments(!a_show)，导致"隐藏"变成"显示"，
   整个功能表现为恰好相反）。
2. 它是**全局开关**，不分视角 → 自由模式里只在"玩家确实处于第一人称"时才打开。
3. 只在"在世界内 + 模式切换"时调用（玩家未加载时调用会崩）。
4. 每秒**断言一次**（状态式，不是边沿式）：引擎或其它系统会重置它。

### 7.6 最终状态机（2026-12-13 01:20 定稿）

    gunWantsView = ManagePlayer && 非场景 && 枪战模式

    枪战: !第一人称视图 → 任务队列 ForceFirstPerson（400ms）
          ShowFirstPersonGeometry(false)    每秒断言
          DrawWeaponMagicHands(false)       只收刀不卸装备
          SetFightingControls(false)        关掉挥砍/攻击镜头位移

    自由: 第一人称 → ShowFirstPersonGeometry(true)
          第三人称 → 完全不碰
          SetFightingControls(true)

### 7.7 传送之后失效（12-13 04:32）

现象：快速旅行/传送后，按 F8 不再切第一人称。

根因：判断条件写的是"精确处于第三人称才纠正"：

    if (camIsThirdPerson()) ...

传送后相机常停在**过渡态（kPCTransition）**或空转态 ——
既不是第一人称也不是第三人称 → 条件永不成立 → 从不纠正。

修法：反过来判断 —— 只要不是第一人称视图就纠正：

    if (!camIsFirstPersonView()) ...

**引擎知识**：相机状态是枚举而不是布尔：

    kFirstPerson=0  kAutoVanity  kVATS  kFree  kIronSights=4
    kFurniture  kPCTransition  kTween  kAnimated  kThirdPerson=9

IsInFirstPerson() / IsInThirdPerson() 各自只匹配**一个**枚举值，
瞄准与过渡时**两者都返回 false**。必须用 IsCurrentState(...) 精确比对，
或者用"是否属于第一人称集合"来判定。

---

## 阶段 8：工程化踩坑（非图形学）

### 8.1 MO2 无法启动游戏 / 工具（Error 5 ACCESS_DENIED）

根因：Windows 硬件强制堆栈保护（CET / Shadow Stack）拦截 usvfs 注入。

修法：

    Set-ProcessMitigation -Name skse64_loader.exe  -Disable UserShadowStack
    Set-ProcessMitigation -Name SkyrimSE.exe       -Disable UserShadowStack
    Set-ProcessMitigation -Name ModOrganizer.exe   -Disable UserShadowStack
    Set-ProcessMitigation -Name usvfs_proxy_x64.exe -Disable UserShadowStack

### 8.2 行为文件（0_master.hkx）污染 → 全员 T-pose / 手臂异常

把 FNIS 输出**手工塞进 Data** 会污染动画图；不同来源的 behavior
（尤其传奇版 hk_2010）混进 SE 的图里，症状就是没手臂、巨手、拔不了刀。

**正确做法**：用 FNIS 按**当前 mod 列表**生成，输出进 MO2 的 Overwrite，
不要手工往 Data 里放文件。

### 8.3 ManagePlayer 开关形同虚设

加了 [View] ManagePlayer=0 之后仍然出问题 ——
原因是后续编辑把某个分支上的 && g_managePlayer 判断**弄丢了**。

**教训**：开关类改动必须 grep 验证"每一处调用点都带条件"，
编译成功不代表逻辑生效。

---

## 图形学专题

### A. alpha 的三种状态

| 状态 | 混合 | 备注 |
|---|---|---|
| 不透明 | ONE / ZERO | 无 alpha 通道 |
| 直通 alpha | SRC_ALPHA / INV_SRC_ALPHA | 颜色未乘 alpha |
| 预乘 alpha | ONE / INV_SRC_ALPHA | 颜色已乘 alpha（火焰贴图） |

over 合成公式：

    C_out = C_src · a_src + C_dst · (1 − a_src)

### B. 深度的非线性

    z_ndc = (f+n)/(f−n) + (2fn)/((f−n)·z_view)

- 近处精度极高，远处几乎全挤在 1.0
- 线性化：z_view = 2fn / (f + n − z_ndc·(f−n))
- 跨引擎比较深度必须线性化，或直接用世界空间距离

### C. FOV 与投影

    P[0][0] = 1 / (aspect · tan(fov_v/2))
    P[1][1] = 1 / tan(fov_v/2)

- fov 变小 → 焦距变长 → 画面被拉近（光学变焦）
- 横纵关系：tan(fov_h/2) = aspect · tan(fov_v/2)
- 16:9 下 80° 纵向 ≈ 110° 横向

### D. 带宽与延迟

    1280×800×4 B = 4.1 MB/帧
    30 Hz → 123 MB/s（上下行合计约 246 MB/s）
    glReadPixels 同步 → GPU 排空，实测 2560×1600 只剩 24 fps

GPU 直连（WGL_NV_DX_interop2 / DXGI 共享纹理）可省掉这一来一回。

### E. D3D11 覆盖层的状态清单

见阶段 3 表格；核心原则是"进入时保存、离开时还原"，
并释放 SRV（否则 D3D 会报资源仍在使用）。

---

## 关键参数表

| 项 | 值 |
|---|---|
| 客端 FBO | RGBA8 1280×800 |
| 导出帧率 | 30 Hz |
| 相机位置 | 世界坐标 + 120（眼高） |
| 常态 FOV | 80°（纵向） |
| 开镜 FOV | 25° |
| 武器槽 | 0 刀 / 1 手枪 / 2 卡宾 / 3 霰弹 / 4 冲锋 / 5 狙击 / 6 突击 / 7 高爆 / 8 双持 |
| 伤害倍率 | DamageScale=200（名义 ×0.5 落地） |
| 相机切换节流 | 400 ms |
| 手臂开关断言 | 1000 ms |

---

## 遗留与后续

1. **GPU 直连**：改用 WGL_NV_DX_interop2 共享纹理，去掉 glReadPixels，
   可同时解决带宽与延迟（客端帧率能提到 60 Hz）。
2. **武器层顿挫**：导出 30 Hz vs 宿主 60 fps；直连后可缓解。
3. **材质兜底**：本机大量表面返回 material none，impact 效果目前靠默认材质。
4. **开镜武器限制**：目前写死"只有狙击枪能开镜"，可按武器表配置。

---

## 附录：可回滚快照

    backup\2026-12-13_0123_working\    视角状态机定稿、枪战可用的完整状态
        skyrim\     源码
        deploy\     CjBridge.dll + ini
        profile\    MO2 的 modlist / plugins / loadorder
        guest\      客端 ac_client.exe
