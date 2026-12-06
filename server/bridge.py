# -*- coding: utf-8 -*-
"""FACER-server 的 HTTP 层：CORS、口令校验、路由、启动。

端点：
  GET  /api/health      探活
  POST /api/turntable   3D 转台（9x5 帧 WebP 或 NDJSON 流）
  POST /api/retouch     2D 局部修复（LaMa，五个部位按强度混合）
"""
from config import *  # noqa: F401,F403
from config import CONF, STATE, LOCK, decode_data_url  # noqa: F401

from flask import jsonify, request  # noqa: F401

import os
from concurrent.futures import ThreadPoolExecutor, as_completed

import retouch as rt  # noqa: F401
from recon import *  # noqa: F401,F403
from recon import _render_frame, _raster, _encode, alpha_to_verts, alpha_to_colors, detect_primary, init_model  # noqa: F401
from skin import *  # noqa: F401,F403
from skin import apply_skin  # noqa: F401

app = Flask(__name__)
app.config["MAX_CONTENT_LENGTH"] = 16 * 1024 * 1024

@app.after_request
def _cors(resp):
    resp.headers["Access-Control-Allow-Origin"] = "*"
    resp.headers["Access-Control-Allow-Headers"] = "Content-Type, X-Face-Token"
    resp.headers["Access-Control-Allow-Methods"] = "GET, POST, OPTIONS"
    resp.headers["Access-Control-Expose-Headers"] = "X-Compute-Ms"
    return resp

@app.before_request
def _check_token():
    """配置了 FACE_TOKEN 时，除健康检查与预检外都要求 X-Face-Token。"""
    if request.method == "OPTIONS":
        return None
    if request.path.rstrip("/") == "/api/health":
        return None
    want = CONF["token"]
    if not want:
        return None
    got = request.headers.get("X-Face-Token", "")
    if got != want:
        return jsonify({"ok": False, "error": "token 不正确"}), 401
    return None

@app.route("/api/<any>", methods=["OPTIONS"])
def _preflight(any):
    return ("", 204)

@app.get("/api/health")
def health():
    return jsonify({
        "ok": True,
        "ready": STATE["ready"],
        "error": STATE["error"],
        "device": STATE["device"],
        "gpu": torch.cuda.get_device_name(0) if torch.cuda.is_available() else None,
        "token_required": bool(CONF["token"]),
        "api": 1,
    })

_LIGHT_CACHE = {}


def _point_buf(n, dev):
    """顶点 8 邻居索引（自阴影平滑用），首次加载后缓存。"""
    pb = _LIGHT_CACHE.get("pb")
    if pb is None:
        fm = np.load(os.path.join(os.path.dirname(__file__), "assets", "face_model.npy"),
                     allow_pickle=True).item()
        pb = torch.from_numpy(np.clip(np.asarray(fm["point_buf"], np.int64), 0, n - 1)).long()
        _LIGHT_CACHE["pb"] = pb
    return pb.to(dev)


def _build_light(colors, normals, verts, dev, amount=0.4, dir_cam=None, follow=True):
    """拟合原图主光，构造重打光上下文。

    follow=True ：「光跟着转台转」（光在模型空间固定）——光照分布与视角无关，
                   可以预计算成静态 ratio，每帧零开销。
    follow=False：「光固定在相机侧」——每帧按旋转后的法线重算，转台时明暗会变。
    """
    import math as _math

    n = torch.from_numpy(np.asarray(normals, np.float32)).to(dev)
    lum = torch.from_numpy(np.asarray(colors, np.float32)).to(dev).mean(-1)
    vis = n[:, 2] < 0
    if not bool(vis.any()):
        return None
    nv, lv = n[vis], lum[vis]
    _step = max(1, int(nv.shape[0]) // 6000)      # 细分后点数可达 56 万，拟合降采样
    nv, lv = nv[::_step], lv[::_step]
    best = (1e9, None, None)
    for th in range(0, 91, 15):
        for ph in range(0, 360, 30):
            t, p = _math.radians(th), _math.radians(ph)
            # 脸朝 -z（相机侧），主光必须在 z<0 半球，否则 n·L 恒为负
            L = torch.tensor([_math.sin(t) * _math.cos(p), _math.sin(t) * _math.sin(p),
                              -_math.cos(t)], device=dev)
            dd = (nv @ L).clamp(min=0)
            A = torch.stack([torch.ones_like(dd), dd], -1)
            sol = torch.linalg.lstsq(A, lv.unsqueeze(-1)).solution.squeeze(-1)
            res = float(((A @ sol - lv) ** 2).mean())
            if res < best[0]:
                best = (res, L, sol)
    _, L0, sol0 = best
    shade = (sol0[0] + sol0[1] * (n @ L0).clamp(min=0)).clamp(0.15, 1.4)

    if dir_cam is None:
        dir_cam = [0.55, 0.30, -0.78]      # 右上前，与典型原光（左上）错开约 45°
    L = torch.tensor(list(dir_cam), device=dev, dtype=torch.float32)
    L = L / L.norm().clamp(min=1e-6)

    if follow:
        # 光跟着转台：法线与几何相对光源不变 → ratio 是静态的，预计算一次
        v0 = torch.from_numpy(np.asarray(verts, np.float32)).to(dev)
        lits = shadow_factor(v0, L, _point_buf(len(verts), dev))
        lam0 = (n @ L).clamp(min=0)
        sn0 = 0.26 + 0.88 * lam0 * lits          # 低环境光 + 高漫反射：阴影对几何更敏感
        r = (sn0 / shade.clamp(min=0.15)).clamp(0.30, 2.2)
        r = (r / r.mean().clamp(min=1e-3)).cpu().numpy().astype(np.float32)[:, None]
        return {"ratio": r, "amount": float(amount), "dev": dev}

    # 光固定在相机侧：正面 yaw=0 的均值作为基准，转台时整体亮度随角度变化
    _lam0 = (n @ L).clamp(min=0)
    _r0 = ((0.26 + 0.88 * _lam0) / shade.clamp(min=0.15)).clamp(0.30, 2.2)
    return {
        "normals": np.asarray(normals, np.float32),
        "L": L, "amb": 0.26, "dif": 0.88,
        "shade": shade, "pb": _point_buf(len(normals), dev),
        "amount": float(amount), "dev": dev,
        "m0": _r0.mean().clamp(min=1e-3),
    }


@app.post("/api/turntable")
def _api_turntable():
    """渲染 yaw x pitch 网格，返回 WebP base64 列表（行优先：pitch 外层）。"""
    t0 = time.time()
    body = request.get_json(force=True, silent=True) or {}
    data = body.get("image") or ""
    res = max(200, min(1400, int(body.get("res") or 1000)))
    yaw_n = int(body.get("yaw_frames") or 9)
    pitch_n = int(body.get("pitch_frames") or 5)
    _yr = body.get("yaw_range")
    yaw_range = 60.0 if _yr is None else float(_yr)      # 0 是合法值（单帧正视），不能用 or
    _pr = body.get("pitch_range")
    pitch_range = 30.0 if _pr is None else float(_pr)
    _subdiv = body.get("subdiv")
    subdiv = 2 if _subdiv is None else max(0, min(3, int(_subdiv)))  # 注意 0 是合法值，不能用 or
    skin = body.get("skin") or {}
    _lt = body.get("light") or {}
    light_on = bool(_lt.get("enabled", True))          # 默认开启重打光 + 自阴影
    light_amt = max(0.0, min(0.9, float(_lt.get("amount") or 0.6)))
    light_dir = _lt.get("dir")
    params = body.get("alpha") or body.get("params")   # alpha=177 维（新标准），params=257（兼容旧调用）
    if not data:
        return jsonify({"ok": False, "error": "缺少 image"}), 400
    try:
        ori = decode_data_url(data)
        print("[tt] skin=", skin, flush=True)
        with LOCK:
            tex_mode = (body.get("texture") or "photo").lower()
            trans, im224, ldm = detect_primary(ori)
        if skin:
            _bgr = cv2.cvtColor(np.asarray(ori), cv2.COLOR_RGB2BGR)
            ori = Image.fromarray(cv2.cvtColor(apply_skin(_bgr, skin, ldm), cv2.COLOR_BGR2RGB))
        with LOCK:
            im224 = im224.to(STATE["device"])
            model = STATE["model"]
            with torch.no_grad():
                model.input_img = im224
                if params:
                    raw = np.asarray(params, dtype=np.float32).reshape(-1)
                    if raw.size == N_ALPHA:                      # 73 维：以该脸基准为底覆盖
                        base257 = STATE.get("alpha_base")
                        if base257 is None:                      # 首次就直接给 alpha：先补一次基准
                            base257 = model.net_recon(im224)[0].detach().cpu().numpy()
                            STATE["alpha_base"] = np.array(base257, copy=True)
                        alpha = np.array(base257, np.float32, copy=True)
                        alpha[ALPHA73_TO_257] = raw               # 只动暴露的 73 位，其余保持原值
                    elif raw.size >= 257:                        # 257 维：直接透传（兼容）
                        alpha = raw[:257]
                    else:
                        return jsonify({"ok": False, "error": "alpha 必须是 73 维"}), 400
                else:
                    alpha = model.net_recon(im224)[0].detach().cpu().numpy()
                    STATE["alpha_base"] = np.array(alpha, copy=True)   # 作为后续 73 维请求的底
            verts = alpha_to_verts(alpha, model).astype(np.float32)
            with torch.no_grad():
                _d_l = model.split_alpha(
                    torch.from_numpy(np.asarray(alpha, np.float32)).view(1, 257).to(STATE["device"]))
                _sh = model.compute_shape(_d_l["id"], _d_l["exp"])
                _rt = model.compute_rotation(_d_l["angle"])
                normals = (model.compute_norm(_sh) @ _rt)[0].detach().cpu().numpy()
                # to_camera 做的是 z_cam = 10 - z_world（翻转 z），法线必须同步翻转，
                # 否则"正面"判成背面、光照方向整体错位（表现为光从侧后方来）
                normals = np.ascontiguousarray(normals)
                normals[:, 2] *= -1.0
            tri = STATE["tri"].astype(np.int64)
            ori_t = torch.from_numpy(np.asarray(ori, dtype=np.float32)).to(
                STATE["device"]
            ) / 255.0
            vt = torch.from_numpy(np.array(verts, copy=True)).unsqueeze(0).to(
                STATE["device"]
            )
            with torch.no_grad():
                v2d = model.to_image(vt.clone())[0].cpu().numpy()
            if subdiv >= 1:
                cv, ct = verts, tri.astype(np.int32)
                cn = np.asarray(normals, np.float32)
                for _ in range(int(subdiv)):
                    cv, ct, _at = subdivide_mesh(cv, ct, attrs=[cn])
                    cn = np.asarray(_at[0], np.float32)
                _ln = np.linalg.norm(cn, axis=1, keepdims=True)
                normals = (cn / np.clip(_ln, 1e-6, None)).astype(np.float32)
                cv_t = torch.from_numpy(np.array(cv, dtype=np.float32, copy=True)).unsqueeze(0)
                with torch.no_grad():
                    c2d = model.to_image(cv_t.to(STATE["device"]).clone())[0].cpu().numpy()
                colors = sample_colors_v2d(torch.from_numpy(c2d), ori_t, trans)
                if tex_mode in ("bfm", "blend"):
                    raw_c = bfm_colors(alpha, model, STATE["device"])
                    cv2_, ct2_, bfm_c = verts, tri.astype(np.int32), raw_c
                    for _ in range(int(subdiv)):
                        cv2_, ct2_, a2 = subdivide_mesh(cv2_, ct2_, attrs=[bfm_c])
                        bfm_c = a2[0]
                    if tex_mode == "bfm":
                        colors = bfm_c
                    else:
                        colors = (0.5 * np.asarray(colors, np.float32) +
                                  0.5 * np.asarray(bfm_c, np.float32)).astype(np.uint8)
                verts, tri = cv, ct.astype(np.int64)
            else:
                colors = sample_colors_v2d(torch.from_numpy(v2d), ori_t, trans)
                if tex_mode == "bfm":
                    colors = bfm_colors(alpha, model, STATE["device"])
                elif tex_mode == "blend":
                    colors = (0.5 * np.asarray(colors, np.float32) +
                              0.5 * np.asarray(bfm_colors(alpha, model, STATE["device"]),
                                               np.float32)).astype(np.uint8)
            colors = np.asarray(colors, np.float32) / 255.0
            lum = colors.mean(-1)
            sat = colors.max(-1) - colors.min(-1)
            bad = ((lum > 0.86) | (lum < 0.05)) & (sat < 0.07)
            if bad.any() and (~bad).any():
                colors[bad] = np.median(colors[~bad], axis=0)
            colors = colors.astype(np.float32)
            cz = float(verts[:, 2].mean())

            light_ctx = None
            if light_on and light_amt > 0:
                try:
                    light_ctx = _build_light(colors, normals, verts, STATE["device"],
                                             amount=light_amt, dir_cam=light_dir,
                                             follow=bool(_lt.get("follow", True)))
                except Exception as exc:      # 光照失败不影响出图
                    print("[tt] 光照不可用:", exc, flush=True)

        yaws = np.linspace(-yaw_range, yaw_range, yaw_n)
        pitches = np.linspace(-pitch_range, pitch_range, pitch_n)
        pairs = [(float(yw), float(p)) for p in pitches for yw in yaws]
        base = int((time.time() - t0) * 1000)

        # 代际标记：新请求会把它 +1，旧请求的渲染循环看到变号就提前收工
        with LOCK:
            STATE["epoch"] = int(STATE.get("epoch") or 0) + 1
            my_epoch = STATE["epoch"]

        meta = {
            "ok": True,
            "ms": base,
            "res": res,
            "yaw_frames": int(yaw_n),
            "pitch_frames": int(pitch_n),
            "yaws": [round(float(a), 1) for a in yaws],
            "pitches": [round(float(a), 1) for a in pitches],
            "verts": int(verts.shape[0]),
            "alpha": [float(x) for x in np.asarray(alpha).reshape(-1)[ALPHA73_TO_257]],
            "groups": GROUPS,
        }

        workers = min(8, os.cpu_count() or 4)

        if body.get("stream"):
            center = (int(pitch_n) // 2) * int(yaw_n) + (int(yaw_n) // 2)
            rest = [i for i in range(len(pairs)) if i != center]

            def gen():
                yield json.dumps({"meta": meta}, ensure_ascii=False) + "\n"
                # 中心帧先出，前端立刻有画面
                yw, p = pairs[center]
                yield json.dumps(
                    {"i": center, "img": _encode(_raster(verts, tri, colors, res, yw, p, cz, light_ctx))},
                    ensure_ascii=False,
                ) + "\n"
                # 光栅留在当前线程（nvdiffrast 的 ctx 是线程局部的），编码并行；
                # 每光栅完一帧就把已编码好的先发出去，前端按 i 落位，乱序安全
                ex = ThreadPoolExecutor(max_workers=workers)
                pending = {}
                superseded = False
                try:
                    for i in rest:
                        if STATE["epoch"] != my_epoch:
                            superseded = True
                            break                     # 已被新请求抢占，停掉旧的
                        yw, p = pairs[i]
                        pending[ex.submit(_encode, _raster(verts, tri, colors, res, yw, p, cz, light_ctx))] = i
                        for f in [x for x in pending if x.done()]:
                            yield json.dumps(
                                {"i": pending.pop(f), "img": f.result()}, ensure_ascii=False
                            ) + "\n"
                    for fut in as_completed(pending):
                        if STATE["epoch"] != my_epoch:
                            superseded = True
                            break
                        yield json.dumps(
                            {"i": pending[fut], "img": fut.result()}, ensure_ascii=False
                        ) + "\n"
                finally:
                    # 被抢占时立即放掉线程池，不等剩余任务，让新请求独占 GPU
                    ex.shutdown(wait=not superseded, cancel_futures=superseded)

            return Response(stream_with_context(gen()), mimetype="application/x-ndjson")

        rasters = []
        for (yw, p) in pairs:
            if STATE["epoch"] != my_epoch:
                break                         # 已被新请求抢占
            rasters.append(_raster(verts, tri, colors, res, yw, p, cz, light_ctx))
        if len(rasters) != len(pairs):
            return jsonify({"ok": False, "superseded": True, "error": "被新请求取代"}), 409
        with ThreadPoolExecutor(max_workers=workers) as ex:
            meta["images"] = list(ex.map(_encode, rasters))
        return jsonify(meta)
    except Exception as exc:
        traceback.print_exc()
        return jsonify({"ok": False, "error": str(exc)}), 500

@app.post("/api/retouch")
def _api_retouch():
    """局部修复：额头/眉间/鱼尾/法令/木偶，按各自强度混合（LaMa）。"""
    import cv2 as _cv2

    t0 = time.time()
    body = request.get_json(force=True, silent=True) or {}
    data = body.get("image") or ""
    if not data:
        return jsonify({"ok": False, "error": "缺少 image"}), 400

    try:
        pil = decode_data_url(data)
    except Exception as exc:
        return jsonify({"ok": False, "error": "图片解码失败: %s" % exc}), 400

    maxw = body.get("res") or 1000
    try:
        maxw = max(320, min(1400, int(maxw)))
    except (TypeError, ValueError):
        maxw = 1000
    if pil.width > maxw:
        r = maxw / float(pil.width)
        pil = pil.resize((maxw, max(1, int(pil.height * r))), Image.LANCZOS)

    try:
        _trans, _im224, ldm = detect_primary(pil)
    except Exception as exc:
        return jsonify({"ok": False, "error": "未检测到人脸: %s" % exc}), 400

    bgr = _cv2.cvtColor(np.asarray(pil), _cv2.COLOR_RGB2BGR)
    weights = body.get("masks") or body.get("weights") or {}
    _skin = {k: float(body.get(k) or 0) for k in ("smooth", "even", "whiten")}
    if not isinstance(weights, dict):
        return jsonify({"ok": False, "error": "masks 必须是对象"}), 400

    try:
        out, info = rt.retouch(
            bgr,
            np.asarray(ldm, dtype=np.float32)[:, :2],
            weights,
            feather=int(body.get("feather") or 13),
            brighten=float(body.get("brighten") if body.get("brighten") is not None else 0.04),
            skin=_skin,
        )
    except Exception as exc:
        traceback.print_exc()
        return jsonify({"ok": False, "error": str(exc)}), 500

    ok, buf = _cv2.imencode(".jpg", out, [int(_cv2.IMWRITE_JPEG_QUALITY), 92])
    if not ok:
        return jsonify({"ok": False, "error": "编码失败"}), 500

    b64 = base64.b64encode(buf.tobytes()).decode()
    return jsonify({
        "ok": True,
        "ms": int((time.time() - t0) * 1000),
        "image": "data:image/jpeg;base64," + b64,
        "info": info,
    })

def main():
    import argparse

    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=5003)
    ap.add_argument("--token", default="")
    ap.add_argument("--device", default="cuda")
    args = ap.parse_args()

    global TOKEN
    TOKEN = (args.token or "").strip()
    os.environ["FACE_TOKEN"] = TOKEN
    CONF["token"] = TOKEN

    print("[bridge] 设备 " + str(args.device), flush=True)
    init_model()
    print("[bridge] 模型就绪", flush=True)
    print("[bridge] 本机 http://127.0.0.1:%d" % args.port, flush=True)
    print("[bridge] 口令 " + ("已启用" if TOKEN else "未设置"), flush=True)
    app.run(host=args.host, port=args.port, threaded=True, use_reloader=False)

if __name__ == "__main__":
    main()
