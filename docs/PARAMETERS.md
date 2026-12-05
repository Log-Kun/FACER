# FACER 3D 参数手册（agent 用）

> 对外标准：**177 维 `alpha` + `skin` 对象**。服务端内部还原成官方 257 维，调用方不用管。

## 0. 交给 agent 的全部数据

| 类别 | 维度 | 说明 |
|---|---|---|
| `image` | 1 张 | 原始图或 2D 修复图，W×H×3 |
| `alpha` | **177** | 3D 骨架（脸型/表情/姿态/光照/平移） |
| `skin` | **16** | 2D 美化（3 基础 + 13 分区去皱） |
| **合计** | **193 个标量 + 1 张图** | |

177 维里视觉效果明确的约 **73 维**（`id` 前 20 + `exp` 前 20 + `angle` 3 + `sh` 27 + `trans` 3），其余是微调或噪声。agent 只需要在这 73 维里动手，`skin` 16 个全有效。

## 1. 分段（177 维，0 = 平均脸）

| 段 | 下标 | 维数 | 含义 | 单位 | 建议边界 |
|---|---|---|---|---|---|
| `id` | `0:80` | 80 | 脸型 / 骨相 | 无量纲 | 前 20 维 ±4.3，其余 ±2.9 |
| `exp` | `80:144` | 64 | 表情 | 无量纲 | 前 20 维 ±3.0，其余 ±1.5 |
| `angle` | `144:147` | 3 | pitch / yaw / roll | **弧度** | ±0.5 |
| `sh` | `147:174` | 27 | 球谐光照 | 无量纲 | ±0.6 |
| `trans` | `174:177` | 3 | 平移 X / Y / Z | 同 `camera_distance=10` | x/y ±0.2；z ∈ [0.5, 3.0] |

响应里的 `groups` 带每段的 `start` / `count` / `range`（滑条幅度）与 `range_head`（前 `head` 维幅度更大），可直接用。

## 2. 调参前必须知道的四件事

1. **`id[0]` 是缩放，不是脸型**。改它只让脸变大变小（实测面积 +30%、宽高比仅变 1.6%）。想改轮廓用 `id[1:20]`，且要推 ±5 以上才看得出来。
2. **大量维度是死的**。`id[20:60]` 只能微调、`id[60:80]` 是数值噪声；`exp[0:20]` 有效、`exp[40:64]` 无响应。别在死维度上浪费动作。
3. **`angle` 是弧度**。传 30 会被当成 30 rad（≈1719°），脸直接转到背面。
4. **改不了肤色**。颜色来自原图逐顶点采样，要改肤色走 `skin`（2D）或换原图。

## 3. 接口

### POST `/api/turntable` — 重建 + 转台渲染

```
Header: X-Face-Token: <token>
Content-Type: application/json

{
  "image":       "data:image/jpeg;base64,...",  // 必填
  "alpha":       [177 个 float],                // 可选，传了就跳过 net_recon
  "res":         1000,                          // 单帧边长，200–1400
  "subdiv":      2,                             // 细分 0–3
  "yaw_frames":  9, "pitch_frames": 5,          // 帧数
  "yaw_range":   60,   "pitch_range": 30,       // ±角度
  "texture":     "photo",                       // photo | blend | bfm
  "skin":        { ... },                       // 可选，2D 美化
  "stream":      true                           // 可选，NDJSON 逐帧
}
```

返回：`images[]`（长度 = `yaw_frames × pitch_frames`，顺序 `images[pitch_idx * yaw_frames + yaw_idx]`）、`alpha[177]`（本次实际参数，作下轮基准）、`groups`、`verts`。耗时约 1.7 s（res=1000、9×5、subdiv=2、GPU）。

`stream: true` 时首行 `{"meta":{...}}`，之后每行 `{"i":帧号,"img":"<base64>"}`；中心帧先到、其余乱序，按 `i` 落位。

### POST `/api/retouch` — 2D 局部修复

```
{ "image": "...", "skin": { "smooth": 0.5, "whiten": 0.3, "wrinkle_forehead": 0.6 } }
```

`skin` 共 **16** 个 0–1 参数：

| 组 | 键 |
|---|---|
| 基础（3） | `smooth` 磨皮 / `even` 肤色均匀 / `whiten` 提亮美白 |
| 去皱（13） | `wrinkle_forehead_up` 额头上 / `wrinkle_forehead_mid` 额头中 / `wrinkle_forehead_low` 额头下 / `wrinkle_glabella_left` `_right` 川字 / `wrinkle_crow_left` `_right` 鱼尾 / `wrinkle_under_eye_left` `_right` 泪沟 / `wrinkle_nasolabial_left` `_right` 法令 / `wrinkle_marionette_left` `_right` 嘴角 |

去皱走 LaMa 掩码重绘；磨皮/均匀/美白走保边滤波。全部乘肤色掩码，不动眼睛、嘴唇、背景。

## 4. 调用顺序

```
① POST /api/retouch    {image, skin}          → 2D 修复图
② POST /api/turntable  {image: 修复图}         → 基准 alpha[177] + 帧
③ agent 改 alpha
④ POST /api/turntable  {image: 修复图, alpha}  → 新帧
```

- ② 必须真的渲染过一遍，`alpha` 只能从响应里拿；同一张图结果**逐位相同**，基准可跨轮复用。
- **换图必须重做 ②**：`id` 就是这张脸的编码，不同图的 alpha 不可互换。
- ① 用 LaMa 修过之后，②④ 不要再传 `skin`（否则等于叠一层快速版处理）。

## 5. 校验（直接抄）

```python
def validate(a):
    assert len(a) == 177
    for i in range(0, 20):    a[i] = max(-4.3, min(4.3, a[i]))
    for i in range(20, 80):   a[i] = max(-2.9, min(2.9, a[i]))
    for i in range(80, 100):  a[i] = max(-3.0, min(3.0, a[i]))
    for i in range(144, 147): a[i] = max(-0.5, min(0.5, a[i]))
    a[174] = max(-0.2, min(0.2, a[174]))
    a[175] = max(-0.2, min(0.2, a[175]))
    a[176] = max(0.5,  min(3.0, a[176]))
    return a
```

## 6. 错误码

| HTTP | 场景 |
|---|---|
| 400 | `image` 缺失 / `alpha` 长度不是 177 |
| 401 | 缺 `X-Face-Token` 或 token 不匹配 |
| 500 | 未检测到人脸 / 推理异常（响应体带 `error`） |
