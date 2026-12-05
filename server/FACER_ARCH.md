# FACER 服务端架构

> 更新于 2026-12-05。客户端是纯 C 程序，所有计算都在这里。

## 一、部署拓扑

```
┌─────────────────────────┐         ┌──────────────────────────────┐
│  Windows                │         │  WSL2 · Ubuntu 22.04         │
│                         │         │                              │
│  FACER.exe (C, 客户端)  │  HTTPS  │  bridge.py (Flask :5003)     │
│    ├─ 上传图片          │ ──────► │    ├─ 3DDFA-V3 (重建)        │
│    ├─ 拖滑条            │  cpolar │    ├─ LaMa (局部修复)        │
│    └─ 显示 3D/图片      │ ◄────── │    └─ 转台渲染 (GPU/nvdiffrast)│
│                         │         │                              │
│  cpolar.exe (隧道)      │         │  .venv (torch 2.14+cu130)    │
│  start_server.ps1       │         │  RTX 5070 Ti 12GB            │
└─────────────────────────┘         └──────────────────────────────┘
```

- **客户端不做任何推理**：`FACER.exe` 只负责 UI、HTTP、缓存。
- **地址下发**：客户端启动时请求 `:5002/api/faceserver`，服务读 `dist/face_server.json` 里的 `{server, token}`。
- **鉴权**：所有 `/api/*` 带 `X-Face-Token`，`/api/health` 除外。

## 二、模块划分

| 文件 | 行数 | 职责 |
|---|---|---|
| `config.py` | 159 | 环境兼容（临时目录、mtcnn 打桩、torch.load patch）、257 维参数布局、`CONF`/`STATE`/`LOCK`、`decode_data_url` |
| `recon.py` | 239 | 模型加载、主脸检测、257 维 → 顶点/颜色、中点细分（numpy 向量化）、单帧光栅（GPU=nvdiffrast / CPU=cython 兜底） |
| `skin.py` | 157 | 皮肤 9 参数（磨皮/均匀/美白/去皱）+ 5 个分区柔边 mask |
| `retouch.py` | 205 | LaMa 局部修复，5 个部位（额纹/川字/鱼尾/法令/木偶）按强度混合 |
| `bridge.py` | 265 | Flask 应用、CORS、口令校验、三个路由、启动 |

**上游代码不动**：`model/`、`face_box/`、`util/`、`configs/` 保持 3DDFA-V3 原样，方便跟官方更新。

## 三、请求流

### 3.1 3D 转台 `/api/turntable`

```
dataURL ──► decode_data_url ──► PIL
                                  │
                    detect_primary（retinaface，多人图取面积最大）
                                  │
                          align_img → 224×224 裁剪
                                  │
                     face_model.recon → alpha(257)
                                  │
              ┌───────────────────┴────────────────────┐
              │ alpha_to_verts（GPU，0.1s）            │
              │ alpha_to_colors（原图投影采样）        │
              └───────────────────┬────────────────────┘
                                  │
                       subdivide_mesh（可选，×4 顶点）
                                  │
                  _render_frame × 45（yaw 9 × pitch 5）
                                  │
                     WebP 编码（q82，透明背景，6~19KB/帧）
```

### 3.2 局部修复 `/api/retouch`

```
dataURL ──► PIL ──► detect_primary ──► ldm(106×2)
                                        │
                 build_part_mask（贝塞尔/椭圆，按部位）
                                        │
                         union mask ──► LaMa（GPU，0.7s）
                                        │
              按各部位 strength 混合 + 提亮 ──► JPEG(92)
```

## 四、端点清单

| 端点 | 方法 | 入参 | 出参 | 实测耗时 |
|---|---|---|---|---|
| `/api/health` | GET | — | `{ok, ready, device, gpu, token_required, api}` | <10ms |
| `/api/turntable` | POST | `image, res(1000), subdiv(2), texture(photo\|blend\|bfm), stream` | `{ok, ms, images:[webp...]}` 或 NDJSON | 3.7s（res=420/subdiv=0）/ 5.1s 首帧（流式） |
| `/api/retouch` | POST | `image, masks:{part:0~1}, res(1000), feather(13), brighten(0.04)` | `{ok, ms, image, info}` | 0.4–2.1s |
| `/api/<any>` | OPTIONS | — | 204（CORS 预检） | — |

**五个修复部位**：`forehead`（额横纹）、`glabella`（眉间）、`crow`（鱼尾）、`nasolabial`（法令）、`marionette`（木偶纹）。

## 五、目录结构

```
/home/syc/FACER-server/
├── config.py            # 公共依赖与全局（必须最先 import）
├── recon.py             # 3DDFA 重建
├── skin.py              # 皮肤参数
├── retouch.py           # LaMa 局部修复
├── bridge.py            # HTTP 层（入口）
├── facer_bridge.py.bak  # 拆分前的单文件备份
├── model/ face_box/ util/ configs/   # 3DDFA-V3 原版
├── .venv/               # Python 3.10 + torch 2.14+cu130
├── weights/
│   └── big-lama.pt -> ~/.cache/torch/hub/checkpoints/big-lama.pt
├── examples/  data/
├── README_FACER.md
├── bridge.out.log / bridge.err.log
└── 测试脚本（verify.py / run_demo.py / test_bridge.py）
```

## 六、启动与排障

```powershell
# Windows 侧（推荐）
D:\FACER\start_server.ps1

# WSL 内手动
cd /home/syc/FACER-server
.venv/bin/python bridge.py --host 0.0.0.0 --port 5003 --token <token>
```

**排障顺序**：
1. `curl -H "X-Face-Token: <token>" http://127.0.0.1:5003/api/health` → 不通说明 bridge 没起
2. `tail -20 bridge.out.log` → 看 traceback
3. `nvidia-smi` → 显存是否被占满（3DDFA 1.5GB + LaMa 1GB）
4. cpolar 域名是否变了（`start_server.ps1` 会自动重写 `face_server.json`）

**已知坑**：
- `bridge.py` 必须从 `FACER-server` 目录启动（`os.chdir(ROOT)` 之前依赖相对路径）
- `config.py` 里的 `_pick_tmp()` 必须最先执行，否则 torch 导入时找不到可写临时目录
- LaMa 把 `pillow` 降到 9.5.0，与 `scikit-image` 的 `>=10.1` 冲突（仅 warning）
- 免费 cpolar 每次重启隧道域名整段变

## 七、重构记录

| 时间 | 动作 |
|---|---|
| 2026-12-05 | `3DDFA-V3` → `FACER-server`；venv shebang 批量修正；`weights/` 软链 |
| 2026-12-05 | 单文件 801 行拆为 `config/recon/skin/retouch/bridge` 五模块；三个端点全部回归通过 |
| 待办 | 前端接线 `/api/retouch`（5 个分区滑条）；`/api/turntable` 改用修过的图 |
