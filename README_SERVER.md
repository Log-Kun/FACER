# 3D 服务（本机运行）

FACER 的 3D 重建依赖 3DDFA-V3（Python + torch + 322MB 权重）。服务只跑自己这台机器（WSL 里的 Ubuntu-22.04），客户端和它同机，不需要"分离部署"。

```
[Windows]  FACER.exe :5002  ──页面──  Edge --app
                 │  X-Face-Token
                 ▼
[WSL]      bridge.py :5003  —— 3DDFA-V3 + 模型（只加载一次，常驻显存）
                 │  可选：cpolar 隧道 → dist/face_server.json（只在需要外网访问时）
```

## 一、启动

一键（推荐）：

```powershell
powershell -ExecutionPolicy Bypass -File D:\Desktop\FACER\start_server.ps1
```

它做三件事：复用/生成 token（存 `.face_token`）→ 在 WSL 里起 bridge → 起 cpolar 并把公网地址写进 `dist\face_server.json`。加 `-Rebuild` 强制换隧道地址。

只在本机用、不需要外网时，直接起 bridge 即可：

```powershell
wsl -d Ubuntu-22.04 -u syc -- bash /mnt/d/Desktop/FACER/server/start_bridge.sh
```

## 二、token（可关）

| 启动参数 | 效果 |
|---|---|
| `--token xxx` | 除 `/api/health`、`OPTIONS` 外，所有请求必须带 `X-Face-Token: xxx`，否则 401 |
| 不带 `--token` | 完全不校验，谁都能调 |

只在本机跑就不用口令，`start_bridge.sh` 里去掉 `--token "$TOK"` 即可；`start_server.ps1` 会按 `.face_token` 自动带上。

其它参数：`--host`（默认 `0.0.0.0`，改 `127.0.0.1` 只许本机）、`--port`（默认 5003）、`--device`（`auto`/`cuda`/`cpu`）。

## 三、客户端配置

`FACER.exe` 同目录（或上一级）的 `face_server.json`：

```json
{"server": "https://xxx.cpolar.top", "token": "可选"}
```

没有这个文件、或 `server` 为空 → 前端回落 `http://127.0.0.1:5003`。改完刷新页面即生效，不用重启 FACER（`/api/faceserver` 每次请求都重读）。面板右上角「设置」可临时覆盖地址与口令。

## 四、接口

| 方法 | 路径 | 作用 |
|---|---|---|
| GET | `/api/health` | 就绪状态、设备、GPU、是否要求 token |
| POST | `/api/turntable` | 图 → 转台帧（`stream:true` 时 NDJSON 流式，中心帧先到） |
| POST | `/api/retouch` | 2D 修复（去皱 / 磨皮 / 肤色 / 提亮），返回修好的图 |

## 五、故障排查

| 现象 | 处理 |
|---|---|
| 面板显示"未连接" | bridge 没起：`curl http://127.0.0.1:5003/api/health` 看 `ready` |
| HTTP 401 `token 不正确` | `face_server.json` 的 `token` 与启动参数不一致；不想校验就去掉 `--token` |
| 首次重建等 15 秒 | 正常，加载模型 + CUDA 预热；之后 0.1–0.2 秒/次 |
| 外网地址打不开 | cpolar 隧道掉了，重跑 `start_server.ps1 -Rebuild` |
| 模型加载失败 | 看 WSL 里 `/tmp/bridge.log`，环境问题见 `D:\Desktop\3DDFA-V3\README_DEPLOY.md` |
