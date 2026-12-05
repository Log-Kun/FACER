# server/ — 3D 服务端（WSL 运行版本的镜像）

真实运行位置是 WSL 里的 `/home/syc/FACER-server/`。这个目录是它的**快照**，纳入版本管理只为记住"和客户端配套的那一版"。

## 为什么不在这里直接跑

服务端依赖 3DDFA-V3 的上游代码（`model/` `face_box/` `util/` `assets/` 权重，约 3.5 GB），这些不进仓库。所以工作流是：

```
改代码 → 在 WSL /home/syc/FACER-server 里改、重启、验证
       → powershell -File ..\sync_server.ps1    # 同步回这里
       → git add server && git commit
```

## 文件

| 文件 | 职责 |
|---|---|
| `bridge.py` | Flask :5003，CORS / 口令校验 / 三个路由 / 启动 |
| `config.py` | 环境兼容层、177 维参数布局与 `GROUPS`、`CONF` / `STATE` / `LOCK` |
| `recon.py` | 模型加载、主脸检测、257 维 → 顶点/颜色、向量化细分、单帧光栅（nvdiffrast / CPU 兜底） |
| `retouch.py` | LaMa 局部修复（额纹 / 川字 / 鱼尾 / 法令 / 木偶） |
| `skin.py` | 磨皮 / 肤色均匀 / 提亮美白（保边滤波 + 肤色掩码） |
| `start_bridge.sh` | WSL 内重启服务（含口令、就绪等待、健康检查） |
| `FACER_ARCH.md` | 架构与请求流 |
| `README_DEPLOY.md` | 从零装环境，含 nvdiffrast 编译的四个坑 |
| `requirements.txt` | 上游依赖清单 |

参数契约（73 维 `alpha` + 16 个 `skin`，共 89）见仓库根的 `docs/AGENT_PROMPT.md`（同时是 agent 的系统提示词）。

## 与客户端的耦合

`bridge.py` 的响应字段（`alpha` 177 维、`groups` 五组）与 `dist/web/index.html` 强绑定，**两边必须一起改、一起提交**，否则滑条索引会错位。
