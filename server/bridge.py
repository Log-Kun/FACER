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

@app.post("/api/turntable")
def _api_turntable():
    """渲染 yaw x pitch 网格，返回 WebP base64 列表（行优先：pitch 外层）。"""
    t0 = time.time()
    body = request.get_json(force=True, silent=True) or {}
    data = body.get("image") or ""
    res = max(200, min(1400, int(body.get("res") or 1000)))
    yaw_n = int(body.get("yaw_frames") or 9)
    pitch_n = int(body.get("pitch_frames") or 5)
    yaw_range = float(body.get("yaw_range") or 60.0)
    pitch_range = float(body.get("pitch_range") or 30.0)
    _subdiv = body.get("subdiv")
    subdiv = 2 if _subdiv is None else max(0, min(3, int(_subdiv)))  # 注意 0 是合法值，不能用 or
    skin = body.get("skin") or {}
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
                for _ in range(int(subdiv)):
                    cv, ct, _ = subdivide_mesh(cv, ct)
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

        yaws = np.linspace(-yaw_range, yaw_range, yaw_n)
        pitches = np.linspace(-pitch_range, pitch_range, pitch_n)
        pairs = [(float(yw), float(p)) for p in pitches for yw in yaws]
        base = int((time.time() - t0) * 1000)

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
                    {"i": center, "img": _encode(_raster(verts, tri, colors, res, yw, p, cz))},
                    ensure_ascii=False,
                ) + "\n"
                # 光栅留在当前线程（nvdiffrast 的 ctx 是线程局部的），编码并行；
                # 每光栅完一帧就把已编码好的先发出去，前端按 i 落位，乱序安全
                with ThreadPoolExecutor(max_workers=workers) as ex:
                    pending = {}
                    for i in rest:
                        yw, p = pairs[i]
                        pending[ex.submit(_encode, _raster(verts, tri, colors, res, yw, p, cz))] = i
                        for f in [x for x in pending if x.done()]:
                            yield json.dumps(
                                {"i": pending.pop(f), "img": f.result()}, ensure_ascii=False
                            ) + "\n"
                    for fut in as_completed(pending):
                        yield json.dumps(
                            {"i": pending[fut], "img": fut.result()}, ensure_ascii=False
                        ) + "\n"

            return Response(stream_with_context(gen()), mimetype="application/x-ndjson")

        rasters = [_raster(verts, tri, colors, res, yw, p, cz) for (yw, p) in pairs]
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
