# -*- coding: utf-8 -*-
"""FACER × 3DDFA-V3 本地桥接服务（127.0.0.1:5003）

- POST /api/reconstruct  {image: dataURL}      → 62 维参数 + 顶点 + 三角面
- POST /api/reparam      {params: [62]}        → 新的顶点（二进制 float32）
- GET  /api/health                             → 就绪状态

模型常驻内存，只加载一次；推理在 GPU，重建只用 CPU 解码（毫秒级）。
"""
import base64
import io
import json
import os
import sys
import threading
import types

ROOT = os.path.dirname(os.path.abspath(__file__))


def _pick_tmp():
    """挑一个当前进程真的能写的临时目录。

    某些受限环境（例如被沙箱托管的子进程）写不了系统 TEMP 或项目目录，
    而 torch/torchvision 导入时会调用 tempfile，失败就直接起不来。
    """
    import tempfile as _tf

    candidates = [
        os.environ.get("FACER_TMP"),
        os.environ.get("TMPDIR"),
        "/tmp" if os.name != "nt" else None,
        r"D:\Desktop\文档\deepseek-harness\default-workspace\.tmp3d",
        os.path.join(ROOT, ".tmp"),
        os.environ.get("TEMP"),
        os.environ.get("TMP"),
    ]
    for cand in candidates:
        if not cand:
            continue
        try:
            os.makedirs(cand, exist_ok=True)
            probe = os.path.join(cand, f".probe_{os.getpid()}.tmp")
            with open(probe, "w", encoding="utf-8") as fh:
                fh.write("x")
            os.remove(probe)
            _tf.tempdir = cand          # 让 tempfile 直接用它，跳过探测
            return cand
        except Exception:
            continue
    return None


TMP_DIR = _pick_tmp()
if TMP_DIR:
    for _k in ("TEMP", "TMP", "TMPDIR"):
        os.environ[_k] = TMP_DIR
    print(f"[bridge] 临时目录 = {TMP_DIR}", flush=True)
else:
    print("[bridge] 警告：找不到可写的临时目录", flush=True)

import numpy as np
import torch
from PIL import Image

sys.path.insert(0, ROOT)
os.chdir(ROOT)

# ---- 与 verify.py 相同的兼容层 ----
_stub = types.ModuleType("mtcnn")
_stub.MTCNN = object
sys.modules.setdefault("mtcnn", _stub)

_orig_torch_load = torch.load


def _torch_load_compat(*args, **kwargs):
    kwargs.setdefault("weights_only", False)
    return _orig_torch_load(*args, **kwargs)


torch.load = _torch_load_compat

os.environ.setdefault("RENDERER", "cpu")

from flask import Flask, Response, jsonify, request  # noqa: E402

from face_box import face_box  # noqa: E402
from model.recon import face_model, bilinear_interpolate  # noqa: E402

# ---------------------------------------------------------------- 参数布局
# 3DDFA-V3 的 alpha 是 257 维：id 80 / exp 64 / alb 80 / angle 3 / sh 27 / trans 3
# 这里只暴露 62 个可解释维度（3DDFA 经典 62 维）：id 40 + exp 10 + angle 3 + trans 3 + sh 6
ID_IDX = list(range(0, 40))
EXP_IDX = list(range(80, 90))
ANGLE_IDX = [224, 225, 226]
TRANS_IDX = [254, 255, 256]
SH_IDX = list(range(227, 233))
# 3DDFA-V3 的 alpha 一共 257 维，全部开放给滑条：
# id 80 + exp 64 + alb 80 + angle 3 + sh 27 + trans 3
ID_IDX = list(range(0, 80))
EXP_IDX = list(range(80, 144))
ALB_IDX = list(range(144, 224))
ANGLE_IDX = [224, 225, 226]
SH_IDX = list(range(227, 254))
TRANS_IDX = [254, 255, 256]

PARAM_IDX = ID_IDX + EXP_IDX + ALB_IDX + ANGLE_IDX + SH_IDX + TRANS_IDX
assert len(PARAM_IDX) == 257, len(PARAM_IDX)

GROUPS = [
    {"key": "id", "label": "身份 / 脸型", "start": 0, "count": 80, "range": 1.2},
    {"key": "exp", "label": "表情", "start": 80, "count": 64, "range": 1.5},
    {"key": "alb", "label": "肤色 / 纹理", "start": 144, "count": 80, "range": 1.0},
    {"key": "angle", "label": "姿态（俯仰 / 偏航 / 翻滚）", "start": 224, "count": 3, "range": 0.6},
    {"key": "sh", "label": "光照", "start": 227, "count": 27, "range": 0.8},
    {"key": "trans", "label": "位置（X / Y / Z）", "start": 254, "count": 3, "range": 0.2},
]

app = Flask(__name__)
app.config["MAX_CONTENT_LENGTH"] = 16 * 1024 * 1024

# 服务端配置（可由命令行覆盖）
CONF = {
    "host": os.environ.get("FACE_HOST", "0.0.0.0"),
    "port": int(os.environ.get("FACE_PORT", "5003")),
    "token": os.environ.get("FACE_TOKEN", ""),   # 空 = 不校验
    "device": os.environ.get("FACE_DEVICE", "auto"),
}

STATE = {
    "ready": False,
    "error": None,
    "model": None,
    "detector": None,
    "device": "cpu",
    "alpha_base": None,      # 最近一次重建的 257 维参数
    "params_base": None,     # 62 维
    "tri": None,
}
LOCK = threading.Lock()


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


def build_args(device):
    import argparse
    return argparse.Namespace(
        device=device, iscrop=True, detector="retinaface",
        ldm68=False, ldm106=False, ldm106_2d=False, ldm134=False,
        seg=False, seg_visible=False, useTex=False, extractTex=False,
        backbone="resnet50", inputpath="examples/", savepath="examples/results",
    )


def init_model():
    if CONF["device"] == "cpu":
        device = "cpu"
    elif CONF["device"] == "cuda":
        device = "cuda"
    else:
        device = "cuda" if torch.cuda.is_available() else "cpu"
    print(f"[bridge] 加载模型 device={device} ...", flush=True)
    args = build_args(device)
    model = face_model(args)
    detector = face_box(args).detector
    STATE.update(model=model, detector=detector, device=device,
                 tri=model.tri.detach().cpu().numpy().astype(np.uint32))
    STATE["ready"] = True
    print("[bridge] READY", flush=True)


def decode_data_url(data_url):
    if "," in data_url:
        data_url = data_url.split(",", 1)[1]
    raw = base64.b64decode(data_url)
    return Image.open(io.BytesIO(raw)).convert("RGB")


def alpha_to_verts(alpha257, model):
    """257 维 → (35709, 3) 相机空间顶点。"""
    a = torch.tensor(np.asarray(alpha257, dtype=np.float32), device=model.device).view(1, 257)
    d = model.split_alpha(a)
    shape = model.compute_shape(d["id"], d["exp"])
    rot = model.compute_rotation(d["angle"])
    shape_t = model.transform(shape, rot, d["trans"])
    v3d = model.to_camera(shape_t.clone())
    return v3d[0].detach().cpu().numpy().astype(np.float32)


def detect_primary(im):
    """检测所有人脸，选包围盒面积最大的那个，返回 (trans_params, 224 张量)。

    face_box/__init__.py 的 retinaface.detector 只取 results_all[0]，
    多人合影里可能选到边缘的小脸，导致重建出"另一个人"。
    """
    import cv2
    import numpy as np
    import torch
    from util.preprocess import align_img

    bound = STATE["detector"]
    inst = getattr(bound, "__self__", None)
    if inst is None or not hasattr(inst, "landmark_model"):
        return bound(im)  # 不是 retinaface 绑定方法，退回原逻辑

    img = cv2.cvtColor(np.asarray(im), cv2.COLOR_RGB2BGR)
    H = img.shape[0]
    _, results_all = inst.landmark_model.infer(img)
    if not results_all:
        raise ValueError("没有检测到人脸")

    idx = (74, 83, 54, 84, 90)

    def area(res):
        pts = np.array([[res[i][0], res[i][1]] for i in idx], dtype=np.float32)
        return float(np.ptp(pts[:, 0]) * np.ptp(pts[:, 1]))

    results = max(results_all, key=area)
    landmarks = np.array([[results[i][0], results[i][1]] for i in idx], dtype=np.float32)
    landmarks[:, -1] = H - 1 - landmarks[:, -1]
    trans_params, im224, _lm, _ = align_img(im, landmarks, inst.lm3d_std)
    im224 = torch.tensor(np.array(im224) / 255., dtype=torch.float32).permute(2, 0, 1).unsqueeze(0)
    return trans_params, im224


def uv_texture(model, alpha_np, im224, ori_pil, trans, res=1024, quality=88):
    """把原图投影到 UV 空间，返回 (jpeg_base64, uv_uint16_bytes)。

    texel -> 224 像素坐标(由 UV 栅格化得到) -> align_img 逆变换 -> 原图采样。
    """
    import base64
    from io import BytesIO
    import numpy as np
    import torch
    import torch.nn.functional as F
    from PIL import Image
    from model.recon import process_uv
    from util.cpu_renderer import MeshRenderer_UV_cpu

    dev = STATE["device"]
    alpha_t = torch.tensor(alpha_np, dtype=torch.float32, device=dev).view(1, 257)
    d = model.split_alpha(alpha_t)
    shape = model.compute_shape(d["id"], d["exp"])
    rot = model.compute_rotation(d["angle"])
    v3d = model.to_camera(model.transform(shape, rot, d["trans"]).clone())
    v2d = model.to_image(v3d)[0]

    uv_np = process_uv(model.uv_coords.detach().cpu().numpy().copy(), res, res)
    uv_t = ((torch.tensor(uv_np, dtype=torch.float32) / (res - 1)) - 0.5) * 2
    uvr = MeshRenderer_UV_cpu(res)
    feat = torch.cat([v2d / 224.0, torch.ones(v2d.shape[0], 1, device=dev)], dim=1).unsqueeze(0)
    with torch.no_grad():
        mask, _d, featmap, _ = uvr(uv_t.unsqueeze(0).clone().cpu(), model.tri.cpu(), feat.cpu())
    xy = featmap[0, :2] * 224.0

    w0, h0, sc, tx, ty = (float(trans[i]) for i in range(5))
    left = w0 * sc / 2 - 112 + (tx - w0 / 2) * sc
    up = h0 * sc / 2 - 112 + (h0 / 2 - ty) * sc
    ox = (xy[0] + left) / sc
    oy = (xy[1] + up) / sc

    ori_np = np.array(ori_pil, dtype=np.float32, copy=True)
    ori_t = torch.from_numpy(ori_np).to(dev).permute(2, 0, 1).unsqueeze(0) / 255.0
    gx = ox * 2.0 / ori_pil.size[0] - 1.0
    gy = oy * 2.0 / ori_pil.size[1] - 1.0
    grid = torch.stack([gx, gy], dim=-1).unsqueeze(0).to(dev)
    tex = F.grid_sample(ori_t, grid, mode="bilinear", align_corners=False)[0]

    m = mask.to(dev).reshape(res, res)
    fill = torch.tensor([0.78, 0.66, 0.58], device=dev).view(3, 1, 1)
    comp = tex * m + fill * (1 - m)
    arr = (comp.clamp(0, 1).permute(1, 2, 0).cpu().numpy() * 255).astype(np.uint8)

    # UV 岛接缝：同一 texel 的 224 坐标在跨岛处会跳变，直接采样会拉出条纹/重影。
    # 用坐标梯度找出这些 texel，再 inpaint 补掉。
    try:
        import cv2
        xy_np = xy.detach().cpu().numpy()
        gx = np.abs(np.diff(xy_np[0], axis=1, prepend=xy_np[0][:, :1]))
        gy = np.abs(np.diff(xy_np[1], axis=0, prepend=xy_np[1][:1, :]))
        bad = (((gx > 6.0) | (gy > 6.0)) & (m.cpu().numpy() > 0.5)).astype(np.uint8)
        if bad.any():
            bad = cv2.dilate(bad, np.ones((3, 3), np.uint8), iterations=2)
            arr = cv2.inpaint(arr, bad, 6, cv2.INPAINT_TELEA)
        seam_px = int(bad.sum())
    except Exception as exc:  # 去接缝失败不应影响主流程
        print("[tex] seam fix skipped:", exc)
        seam_px = -1

    buf = BytesIO()
    if os.environ.get("UV_DEBUG"):
        step = max(res // 10, 1)
        arr[::step, :] = [255, 0, 0]
        arr[:, ::step] = [0, 0, 255]
        k = max(res // 8, 1)
        arr[:k, :k] = [255, 0, 0]
        arr[:k, -k:] = [0, 255, 0]
        arr[-k:, :k] = [0, 0, 255]
        arr[-k:, -k:] = [255, 255, 0]

    Image.fromarray(arr).save(buf, format="JPEG", quality=quality, optimize=True)
    b64 = base64.b64encode(buf.getvalue()).decode("ascii")
    try:
        print(f"[tex] seam_px={seam_px} res={res}")
    except Exception:
        pass

    uv_q = np.clip(np.round(uv_np[:, :2] / (res - 1) * 65535), 0, 65535).astype(np.uint16)
    return b64, uv_q.tobytes()


def alpha_to_colors(alpha257, model, input_img=None, ori_img=None, trans=None):
    """257 维 → (35709, 3) 顶点色。

    官方 extractTex 的核心是「把原图投影到顶点上」：可见区域直接用照片
    颜色（真实肤色、眼窝、唇色、鼻侧阴影），背向相机的顶点才退回
    PCA 反照率 + SH 光照。只用 PCA 会让每张脸都变成同一张平光贴纸。
    """
    a = torch.tensor(np.asarray(alpha257, dtype=np.float32), device=model.device).view(1, 257)
    d = model.split_alpha(a)
    with torch.no_grad():
        albedo = model.compute_albedo(d["alb"])                    # (1,N,3) 0-1
        shape = model.compute_shape(d["id"], d["exp"])
        norm = model.compute_norm(shape)                           # (1,N,3)
        rot = model.compute_rotation(d["angle"])
        norm_r = norm @ rot
        pca = model.compute_texture(albedo, norm_r, d["sh"])[0]    # (N,3) 0-1

        if input_img is not None:
            v3d = model.to_camera(model.transform(shape, rot, d["trans"]).clone())
            v2d = model.to_image(v3d)                              # (1,N,2)
            if ori_img is not None and trans is not None:
                # 直接把顶点投到原图（不是 224 裁剪图），保留高频细节
                w0, h0, s_tr, tx, ty = (float(trans[i]) for i in range(5))
                left = w0 * s_tr / 2 - 112 + (tx - w0 / 2) * s_tr
                up = h0 * s_tr / 2 - 112 + (h0 / 2 - ty) * s_tr
                ox = ((v2d[0, :, 0] + left) / s_tr).clamp(0, ori_img.shape[1] - 1)
                oy = ((v2d[0, :, 1] + up) / s_tr).clamp(0, ori_img.shape[0] - 1)
                img_col = bilinear_interpolate(ori_img, ox, oy)
            else:
                img_col = bilinear_interpolate(
                    input_img[0].permute(1, 2, 0),
                    v2d[0, :, 0],
                    223.0 - v2d[0, :, 1],
                )                                                  # (N,3)
            vis = (norm_r[0, :, 2] < 0)
            col = torch.where(vis.unsqueeze(-1), img_col, pca)
        else:
            col = pca

        col = (col.clamp(0.0, 1.0) * 255.0).to(torch.uint8)
    return col.cpu().numpy().astype(np.uint8)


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


@app.post("/api/reconstruct")
def reconstruct():
    if not STATE["ready"]:
        return jsonify({"ok": False, "error": STATE["error"] or "模型尚未加载完成"}), 503
    body = request.get_json(silent=True) or {}
    data_url = body.get("image")
    if not data_url:
        return jsonify({"ok": False, "error": "缺少 image 字段"}), 400

    try:
        im = decode_data_url(data_url)
    except Exception as exc:
        return jsonify({"ok": False, "error": f"图片解析失败: {exc}"}), 400

    model, detector = STATE["model"], STATE["detector"]
    try:
        with LOCK:
            t0 = __import__("time").time()
            _trans, im_tensor = detect_primary(im)
            im_tensor = im_tensor.to(STATE["device"])
            with torch.no_grad():
                model.input_img = im_tensor
                alpha = model.net_recon(im_tensor)[0].detach().cpu().numpy()
            verts = alpha_to_verts(alpha, model)
            ori_np = np.asarray(im).astype(np.float32) / 255.0
            ori_t = torch.from_numpy(ori_np).to(STATE["device"])
            colors = alpha_to_colors(alpha, model, im_tensor, ori_t, _trans)
            ms = (__import__("time").time() - t0) * 1000
    except Exception as exc:
        import traceback
        traceback.print_exc()
        return jsonify({"ok": False, "error": f"重建失败: {exc}"}), 500

    params = [float(alpha[i]) for i in PARAM_IDX]
    STATE["alpha_base"] = alpha
    STATE["params_base"] = params

    tex_b64, uv_bytes, tex_ms = None, b"", 0.0
    try:
        _t1 = __import__("time").time()
        with LOCK:
            tex_b64, uv_bytes = uv_texture(model, alpha, im_tensor, im, _trans, res=1024)
        tex_ms = (__import__("time").time() - _t1) * 1000
    except Exception as exc:  # 纹理失败不影响几何链路
        app.logger.warning("uv_texture failed: %s", exc)

    return jsonify({
        "ok": True,
        "ms": round(ms, 1),
        "tex_ms": round(tex_ms, 1),
        "params": params,
        "groups": GROUPS,
        "positions": base64.b64encode(verts.tobytes()).decode(),
        "colors": base64.b64encode(colors.tobytes()).decode(),
        "alpha": base64.b64encode(np.asarray(alpha, dtype=np.float32).tobytes()).decode(),
        "indices": base64.b64encode(STATE["tri"].astype(np.uint16).tobytes()).decode(),
        "vert_count": int(verts.shape[0]),
        "tri_count": int(STATE["tri"].shape[0]),
        "texture": tex_b64,
        "uv": base64.b64encode(uv_bytes).decode() if uv_bytes else None,
    })


@app.post("/api/reparam")
def reparam():
    if not STATE["ready"]:
        return jsonify({"ok": False, "error": "模型尚未加载完成"}), 503
    body = request.get_json(silent=True) or {}
    params = body.get("params")
    if not isinstance(params, list) or len(params) != 62:
        return jsonify({"ok": False, "error": "params 必须是 62 个数字"}), 400

    base = None
    raw_alpha = body.get("alpha")
    if isinstance(raw_alpha, str) and raw_alpha:
        try:
            arr = np.frombuffer(base64.b64decode(raw_alpha), dtype=np.float32)
            if arr.size == 257:
                base = arr.copy()
        except Exception:
            base = None
    if base is None:
        base = STATE["alpha_base"]
    if base is None:
        return jsonify({"ok": False, "error": "请先上传图片重建"}), 409
    alpha = np.asarray(base, dtype=np.float32).copy()
    for slot, idx in enumerate(PARAM_IDX):
        alpha[idx] = float(params[slot])

    model = STATE["model"]
    try:
        with LOCK:
            t0 = __import__("time").time()
            verts = alpha_to_verts(alpha, model)
            ms = (__import__("time").time() - t0) * 1000
    except Exception as exc:
        return jsonify({"ok": False, "error": f"重参数化失败: {exc}"}), 500

    return Response(
        verts.tobytes(),
        status=200,
        mimetype="application/octet-stream",
        headers={"X-Compute-Ms": str(round(ms, 1))},
    )


def _lan_ips():
    """列出本机可用于局域网访问的 IPv4 地址。"""
    import socket
    ips = set()
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            ip = info[4][0]
            if not ip.startswith("127."):
                ips.add(ip)
    except Exception:
        pass
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("223.5.5.5", 80))
        ips.add(s.getsockname()[0])
        s.close()
    except Exception:
        pass
    return sorted(ips)


def main():
    import argparse
    ap = argparse.ArgumentParser(description="3DDFA-V3 重建服务（FACER 3D 面板后端）")
    ap.add_argument("--host", default=CONF["host"], help="监听地址，默认 0.0.0.0（局域网可访问）")
    ap.add_argument("--port", type=int, default=CONF["port"], help="监听端口，默认 5003")
    ap.add_argument("--token", default=CONF["token"], help="共享口令；设置后客户端需带 X-Face-Token")
    ap.add_argument("--device", default=CONF["device"], choices=["auto", "cuda", "cpu"])
    a = ap.parse_args()
    CONF.update(host=a.host, port=a.port, token=a.token, device=a.device)

    print("[bridge] 启动中 ...", flush=True)
    try:
        init_model()
    except Exception as exc:
        STATE["error"] = str(exc)
        print(f"[bridge] 模型加载失败: {exc}", flush=True)

    print(f"[bridge] 监听 {CONF['host']}:{CONF['port']}", flush=True)
    if CONF["host"] in ("0.0.0.0", "::"):
        for ip in _lan_ips():
            print(f"[bridge]   局域网 http://{ip}:{CONF['port']}", flush=True)
        print(f"[bridge]   本机   http://127.0.0.1:{CONF['port']}", flush=True)
        print("[bridge] 客户端配置：在 FACER.exe 同目录 face_server.txt 写 `<IP>:<端口>`", flush=True)
    if CONF["token"]:
        print("[bridge] 已启用口令校验（X-Face-Token）", flush=True)
    else:
        print("[bridge] 未设口令，同网段任何人都能调用；对外演示建议加 --token", flush=True)

    # 不启用 reloader / 多进程，避免重复加载模型
    app.run(host=CONF["host"], port=CONF["port"], debug=False, threaded=True, use_reloader=False)


if __name__ == "__main__":
    main()
