# 3D 服务分离部署（B 方案：本机/局域网服务器 + 轻客户端）

FACER 的 3D 面部重建依赖 3DDFA-V3（Python + torch + 322MB 权重，环境约 3.5 GB）。
把这套环境放在**一台**机器上跑成 HTTP 服务，其他机器只装 `FACER.exe`（6.5 MB）即可使用，这是当前分发成本最低的形态。

```
[服务器]  facer_bridge.py  :5003  ← 3DDFA-V3 + 模型（只加载一次）
              ▲
              │ HTTP（局域网 / 可换成公网或隧道）
              │
[客户端]  FACER.exe :5002 ── 页面 ── three.js 渲染 + 62 维滑条
```

## 一、服务器端

```powershell
cd D:\Desktop\3DDFA-V3
.\.venv\Scripts\python.exe facer_bridge.py --host 0.0.0.0 --port 5003 --token 你的口令
```

启动后控制台会打印可用地址：

```
[bridge] 监听 0.0.0.0:5003
[bridge]   局域网 http://10.126.16.70:5003
[bridge]   本机   http://127.0.0.1:5003
[bridge] 已启用口令校验（X-Face-Token）
```

参数：

| 参数 | 默认 | 说明 |
|---|---|---|
| `--host` | `0.0.0.0` | `127.0.0.1` 只允许本机；`0.0.0.0` 局域网可访问 |
| `--port` | `5003` | 与客户端 `face_server.txt` 一致 |
| `--token` | 空 | 设了就要客户端带 `X-Face-Token`，不设则同网段任何人都能调 |
| `--device` | `auto` | `cuda` / `cpu` |

**必须在 Windows 防火墙放行入站**（管理员 PowerShell）：

```powershell
netsh advfirewall firewall add rule name="FACER 3D Bridge" dir=in action=allow protocol=TCP localport=5003
```

没放行时，本机自己访问 `http://本机IP:5003` 能通，但别的机器连不上——这是最常见的"连不上"原因。

也可以把命令写成 `start_server.bat` 放桌面，双击即起：

```bat
@echo off
cd /d D:\Desktop\3DDFA-V3
.venv\Scripts\python.exe facer_bridge.py --host 0.0.0.0 --port 5003 --token facer2026
pause
```

## 二、客户端

`FACER.exe` 同目录放 `face_server.txt`（没有这个文件或全是注释就自动用本机 5003 并拉起本地 Python）：

```
# 服务器地址
10.126.16.70:5003
token=facer2026
```

改完重启 FACER。地址解析优先级：

1. 地址栏参数 `?face_api=http://ip:port&face_token=xxx`（临时调试）
2. 浏览器 `localStorage.facer3d`（面板里点「设置」写入，存在这台机器的浏览器里）
3. `face_server.txt`（由 FACER 经 `GET /api/faceserver` 下发给页面）
4. 都没有 → `http://127.0.0.1:5003`

面板标题右侧会显示当前连的服务器地址，点「设置」可以随时改。

## 三、行为约定

- **服务器已可达**：客户端**不启动**本地 Python，只走网络。
- **服务器不可达**：控制台打印"远端连不上，尝试本机兜底"，若本机装了 3DDFA 环境则照常启动本地服务；没装就只是连不上（前端显示"3D 服务未连接"）。
- **模型只加载一次**：服务端启动那 15 秒之后，所有客户端都是热的（重建 0.1–0.2 秒）。
- **单卡串行**：请求在服务端排队，热态单次约 150 ms，实测可支撑 6–7 人同时使用；人多时前端会显示"重建中"。
- **回传体积**：每次重建 428 KB（35 709 顶点 × float32）。千兆局域网 <10 ms，Wi-Fi 约 30–80 ms。

## 四、换一台机器做服务器

1. 那台机器装 3DDFA-V3 环境（见 `D:\Desktop\3DDFA-V3\README_DEPLOY.md`）；
2. 用 `--host 0.0.0.0` 起服务，记下 IP；
3. 放行防火墙 5003；
4. 各客户端把 `face_server.txt` 改成该 IP + 口令。

## 五、故障排查

| 现象 | 原因 / 处理 |
|---|---|
| 面板显示"未连接" | 服务端没起；或端口不对；或防火墙未放行 |
| 提示 `token 不正确`（HTTP 401） | `face_server.txt` 里的 `token=` 与服务端 `--token` 不一致 |
| 本机 IP 能通、别的机器不通 | 防火墙入站规则；或两台机器不在同一网段 |
| 首次重建 15 秒 | 正常，服务端加载模型 + CUDA 预热；之后 0.1–0.2 秒 |
| 服务端报"模型加载失败" | 见 `D:\Desktop\3DDFA-V3\README_DEPLOY.md` 的环境检查 |
| 想彻底关掉远端 | 把 `face_server.txt` 清空成全注释，或删掉该文件 |

## 六、往公网走（C 方案，未实施）

- 云 GPU 机器（如华为云 GPU ECS）内跑同样的 `facer_bridge.py --host 0.0.0.0`，前面挂 Nginx/HTTPS 并强制 token；
- 校园网/家庭宽带通常禁止入站，需要 frp、Cloudflare Tunnel 或 Tailscale 打通；
- 公网部署要把 `MAX_CONTENT_LENGTH` 收紧（现在 16 MB）、限制单 IP 频率，并考虑把 428 KB 的顶点流改成 float16 或 Draco 压缩。
