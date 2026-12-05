# FACER 参数手册（agent 用）

> 对外标准：**73 维 `alpha` + 16 个 `skin` 参数**。
> 服务端内部以「这张脸的完整 257 维」为底、只覆盖这 73 位，所以砍维度不会让人脸失真。

## 0. 传给 agent 的全部数据：89 个标量 + 1 张图

| 类别 | 维度 | 说明 |
|---|---|---|
| `image` | 1 张 | 原始图或 2D 修复图，W×H×3 |
| `alpha` | **73** | 3D 骨架 |
| `skin` | **16** | 2D 美化 |
| **合计** | **89** | |

89 是**接口里要传的维度**，不等于都有效。判据分两种——`id` 影响全脸轮廓，用全脸 RMS；`exp` 只动嘴/眉/眼，用 landmark 局部位移（全脸平均会把它稀释掉）：

| 段 | 接口 | 有效 | 判据 | 弱维 |
|---|---|---|---|---|
| `id` 0–19 | 20 | 8（0–6、8） | RMS ≥2.4% | 7、9–19 共 12 个（1.1–2.1%） |
| `exp` 20–39 | 20 | 14 | 局部 ≥2.5% | 26、28、32、34、36、37 共 6 个 |
| `angle` / `sh` / `trans` | 3 / 27 / 3 | 全部 | — | — |
| **3D 小计** | **73** | **55** | | **18** |
| `skin` | 16 | 16 | — | — |
| **合计** | **89** | **71** | | **18** |

逐维依据见 `docs/ALPHA_DICT.md`（技术描述 + 美容语义 + 对称性）。

## 1. `alpha` 73 维（0 = 平均脸）

| 段 | 下标 | 维数 | 含义 | 单位 | 建议边界 |
|---|---|---|---|---|---|
| `id` | `0:20` | 20 | 脸型 / 骨相 | 无量纲 | ±4.3 |
| `exp` | `20:40` | 20 | 表情 | 无量纲 | ±3.0 |
| `angle` | `40:43` | 3 | pitch / yaw / roll | **弧度** | ±0.5 |
| `sh` | `43:70` | 27 | 球谐光照 | 无量纲 | ±0.6 |
| `trans` | `70:73` | 3 | 平移 X / Y / Z | 同 `camera_distance=10` | x/y ±0.2；z ∈ [0.5, 3.0] |

响应里的 `groups` 带每段的 `start` / `count` / `range`，可直接用。

## 2. 调参前必须知道的四件事

1. **`alpha[0]` 是缩放，不是脸型**。改它只让脸变大变小（实测面积 +47%、宽高比仅变 0.4%）。想改轮廓用 `alpha[1:20]`，且要推 ±5 以上才看得出来。
2. **`angle` 是弧度**。传 30 会被当成 30 rad（≈1719°），脸直接转到背面。
3. **改不了肤色**。颜色来自原图逐顶点采样，要改肤色走 `skin` 或换原图。
4. **73 之外的维度动不了**。`id` 只暴露前 20 维，剩下的由服务端用该脸基准保持原值——这是刻意的，别试图构造 257 维。

## 3. 接口

### POST `/api/turntable` — 重建 + 转台渲染

```
Header: X-Face-Token: <token>
Content-Type: application/json

{
  "image":       "data:image/jpeg;base64,...",  // 必填
  "alpha":       [73 个 float],                 // 可选，传了就跳过 net_recon
  "res":         1000,                          // 单帧边长，200–1400
  "subdiv":      2,                             // 细分 0–3
  "yaw_frames":  9, "pitch_frames": 5,          // 帧数
  "yaw_range":   60,   "pitch_range": 30,       // ±角度
  "texture":     "photo",                       // photo | blend | bfm
  "skin":        { ... },                       // 可选，2D 美化
  "stream":      true                           // 可选，NDJSON 逐帧
}
```

返回：`images[]`（长度 = `yaw_frames × pitch_frames`，顺序 `images[pitch_idx * yaw_frames + yaw_idx]`）、`alpha[73]`（本次实际参数，作下轮基准）、`groups`、`verts`。耗时约 1.7 s（res=1000、9×5、subdiv=2、GPU）。

`stream: true` 时首行 `{"meta":{...}}`，之后每行 `{"i":帧号,"img":"<base64>"}`；中心帧先到、其余乱序，按 `i` 落位。

### POST `/api/retouch` — 2D 局部修复

```
{ "image": "...", "skin": { "smooth": 0.5, "whiten": 0.3, "wrinkle_nasolabial_left": 0.6 } }
```

`skin` 共 **16** 个 0–1 参数：

| 组 | 键 |
|---|---|
| 基础（3） | `smooth` 磨皮 / `even` 肤色均匀 / `whiten` 提亮美白 |
| 去皱（13） | `wrinkle_forehead_up` `_mid` `_low` 额头三段 / `wrinkle_glabella_left` `_right` 川字 / `wrinkle_crow_left` `_right` 鱼尾 / `wrinkle_under_eye_left` `_right` 泪沟 / `wrinkle_nasolabial_left` `_right` 法令 / `wrinkle_marionette_left` `_right` 嘴角 |

部位名自带语义，不需要坐标——要"压淡法令纹"直接写 `wrinkle_nasolabial_left/right`。

去皱走 LaMa 掩码重绘；磨皮/均匀/美白走保边滤波。全部乘肤色掩码，不动眼睛、嘴唇、背景。

## 4. 调用顺序

```
① POST /api/retouch    {image, skin}          → 2D 修复图
② POST /api/turntable  {image: 修复图}         → 基准 alpha[73] + 帧
③ agent 改 alpha（和/或 skin）
④ POST /api/turntable  {image: 修复图, alpha}  → 新帧
```

- ② 必须真的渲染过一遍，`alpha` 只能从响应里拿；同一张图结果**逐位相同**，基准可跨轮复用。
- **换图必须重做 ②**：`id` 就是这张脸的编码，不同图的 alpha 不可互换。
- ① 用 LaMa 修过之后，②④ 不要再传 `skin`（否则等于叠一层快速版处理）。
- 原样回传 ② 拿到的 73 维，渲染结果与 ② 完全一致（实测面积、宽高比、轮廓均相同），可以放心做增量修改。

## 5. 校验（直接抄）

```python
def validate(a):
    assert len(a) == 73
    for i in range(0, 20):   a[i] = max(-4.3, min(4.3, a[i]))   # id
    for i in range(20, 40):  a[i] = max(-3.0, min(3.0, a[i]))   # exp
    for i in range(40, 43):  a[i] = max(-0.5, min(0.5, a[i]))   # 弧度
    for i in range(43, 70):  a[i] = max(-0.6, min(0.6, a[i]))   # sh
    a[70] = max(-0.2, min(0.2, a[70]))
    a[71] = max(-0.2, min(0.2, a[71]))
    a[72] = max(0.5,  min(3.0, a[72]))
    return a
```

## 6. 错误码

| HTTP | 场景 |
|---|---|
| 400 | `image` 缺失 / `alpha` 长度不是 73 |
| 401 | 缺 `X-Face-Token` 或 token 不匹配 |
| 500 | 未检测到人脸 / 推理异常（响应体带 `error`） |
