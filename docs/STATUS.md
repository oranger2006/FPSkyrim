# 进度与下一步（2026-12-10 02:1x，客端 AssaultCube）

## 已打通

```
宿主 Skyrim (SKSE 插件, CommonLibSSE-NG 10.1.0)
  · 每帧读玩家相机 → 共享内存 Local\CJBRIDGE_v1（pos/forward/yaw/pitch/fov）
  · 在 MenuManagerDrawInterfaceStart（REL 82084）之前合成客端画面
  · 洋红抠像 + alpha 混合（键值 255,0,255）
  · 输入钩子 WH_KEYBOARD_LL / WH_MOUSE_LL：左键→pad[1]bit0、右键→bit1、
    滚轮→pad[3] 上下计数器（并吞掉事件，避免 Skyrim 自己响应）
  · 退出时 DllMain 杀掉 ac_client.exe（无窗口客端不残留）

客端 AssaultCube（自编译，无窗口）
  · SDL_WINDOW_HIDDEN，1280×720
  · 帧末 glReadPixels 颜色+深度 → 共享内存（导出点在 gl_drawframe 内、武器之后）
  · 世界照常渲染以便加载材质，随后洋红清屏丢弃其像素
  · 只重新绘制：手雷(renderbounceents) + 枪口火焰粒子(PT_HUDFLASH) + 武器(drawhudgun)
  · 相机朝向由宿主驱动（yaw/pitch 已校准，位置保持本地）
  · 左键开火（player1->attacking）、滚轮循环所有持有武器、右键狙击开镜
  · 无限弹药（每帧填满 ammo/mag）

已验证（日志/像素）
  · 客端导出帧 frameCount 递增、背景纯洋红 255,0,255
  · 宿主 input: LMB down / wheel 日志存在
```

## 未解决

```
① 枪口火焰看不见
   rendermodel.cpp:998 条件：weaponsel == lastattackweapon &&
                            lastmillis - lastaction < flashtime()
   lastaction 由 weapon.cpp:22 updatelastaction() 在真正开枪时写入。
   我们只设 player1->attacking = true，武器可能没走到 attack() →
   lastaction 不更新 → 条件不成立。
   下一步：确认 attacking 是否触发武器 attack()；必要时直接调用
           player1->weaponsel->attack(false, 1) 或 updatelastaction(player1)。
   （lastattackweapon 已在换枪时同步，见 main.cpp:119）

② 上下视角：已修好（宿主发 GetAngleX，客端取反）

③ 尚未开始
   · 准星（宿主自绘）
   · 左键 → 宿主 raycast → 对 Skyrim NPC 伤害
   · 锁第一人称 + 隐藏 Skyrim 身体（PLAN §10）
   · 深度合成（PLAN §4，客端已在导出深度，但值域异常需先修）
```

## 关键文件

```
D:\Janimemod\CjBridge\skyrim\plugin.cpp        宿主插件（相机/合成/输入/生命周期）
D:\Janimemod\CjBridge\skyrim\gunrender.h       宿主自绘武器（已停用，InsetPercent>0 时不画）
D:\Janimemod\CjBridge\docs\PLAN.md             方案（含 §10 锁视角、§11 武器保留、§12 交互定稿）
D:\Janimemod\CjBridge\docs\CONTRACT.md         契约（所有权/单位/通道/生命周期）
D:\Janimemod\_ref\ac\AC-master\source\src\     客端源码（main.cpp / rendergl.cpp / rendermodel.cpp）
D:\Janimemod\ac\ac_client.exe                  运行用客端
D:\Janimemod\CjBridge\launch_v2.cmd            启动器（ac_douze + Skyrim，退出时杀客端）
```

## 调试手段

```
D:\Janimemod\CjBridge\cjbridge.log     宿主日志（相机矩阵、input:、composited）
D:\Janimemod\CjBridge\guest.log        客端日志（cam:、input: switched to slot、scope）
cs16\cjsource\cjcheck.exe              读共享内存（帧号/颜色均值/深度范围）
cs16\cjsource\pix.exe                  读指定像素（验证洋红与武器像素）
```

---

## 2026-12-10 13:25 追加

### 已确认可用
- 客端无窗口渲染 + 1280×720 导出（限流 60Hz）
- 宿主合成（UI 前）、洋红抠像（点采样，避免边缘粉边）
- 相机：yaw 来自 `PlayerCharacter::GetAngleZ()`，pitch 来自 `GetAngleX()`
- 武器：按 AC 原表（`source/src/server.h:523 gunstats[]`）分伤害/射速/弹丸/射程
- 开火：帧 tick 触发（钩子只记状态，避免低层钩子超时被系统摘除）
- 枪纯黑：已修（`rendermodel.cpp` 立即绘制路径 + `ANIM_DYNALLOC` 强制满亮）
- 地图：加载后开辟半径 96 格空地

### 未解决（按优先级）
1. **间隔性闪退**：最新日志停在连续击杀 NPC 的过程中。怀疑点：
   - 帧 tick 里做 Actor 遍历 + 扣血，引擎尚未到安全点
   - 下一步：把伤害投递到任务队列（`RE::TaskQueueInterface::QueueTask`）或改用 `TESHitEvent`，
     不要在相机 tick 里直接改 ActorValue
2. **瞄准不跟手**：链路固有延迟
   - 宿主帧 N 发相机 → 客端下一帧读 → 导出 → 宿主帧 N+1~2 合成
   - 约 2–3 帧（33–50ms）
   - 改善方向：导出不再限流（或 8ms）、宿主在帧首而非 UI 前发布相机、
     或改用共享纹理（NV_DX_interop2）省掉读回
3. **UI 菜单里鼠标**：已改为 `menuStack` 非空即算菜单，待验证
4. **遮挡**：`TES::Pick` 裸调用会崩，需要完整初始化 `bhkPickData`（collector/filter），
   参考 SkyDoom `Plugin.cpp` 的 `ResolveSkyDoomHitPipeline` 附近写法
5. **赏金/敌意**：`DamageActorValue` 绕过犯罪系统；正规做法是 `RE::HitData::Populate` +
   `DoDamage`，且必须在安全线程调用

### 调试入口
- `D:\Janimemod\CjBridge\cjbridge.log`：`fire:`、`node m=`、`composited`
- `D:\Janimemod\CjBridge\guest.log`：`cam:`、`input: switched`、`scope`、`map:`
