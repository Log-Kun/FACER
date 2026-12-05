# -*- coding: utf-8 -*-
"""FACER × 3DDFA-V3 本地桥接服务（127.0.0.1:5003）

- POST   {image: dataURL}      → 62 维参数 + 顶点 + 三角面
- GET  /api/health                             → 就绪状态

模型常驻内存，只加载一次；推理在 GPU，重建只用 CPU 解码（毫秒级）。
"""
import base64
import io
import json
import os
import sys
import threading
import traceback
import time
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

import cv2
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

from flask import Flask, Response, jsonify, request, stream_with_context  # noqa: E402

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


def _region_masks(h, w, ldm):
    """按 106 点 landmark 生成五个去皱分区的柔边 mask（原图坐标）。"""
    y_chin = float(ldm[14, 1])          # 下巴
    x_l = float(ldm[0, 0])              # 左轮廓
    x_r = float(ldm[32, 0])             # 右轮廓
    brow_y = float((ldm[35, 1] + ldm[45, 1]) / 2.0)   # 眉上缘
    fw = max(1.0, x_r - x_l)
    fh = max(1.0, y_chin - brow_y)
    cx = (x_l + x_r) / 2.0
    eye_y = float((ldm[66, 1] + ldm[83, 1]) / 2.0)

    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)

    def ell(cx_, cy_, rx, ry):
        v = 1.0 - (((xx - cx_) / max(1.0, rx)) ** 2 + ((yy - cy_) / max(1.0, ry)) ** 2)
        return np.clip(v, 0.0, 1.0).astype(np.float32)

    def band(p0, p1, r):
        px, py = xx - p0[0], yy - p0[1]
        dx, dy = p1[0] - p0[0], p1[1] - p0[1]
        l2 = max(1.0, dx * dx + dy * dy)
        t = np.clip((px * dx + py * dy) / l2, 0.0, 1.0)
        dist = np.sqrt((px - t * dx) ** 2 + (py - t * dy) ** 2)
        return np.clip(1.0 - dist / max(1.0, r), 0.0, 1.0).astype(np.float32)

    return {
        # 抬头纹：眉上方一条横带
        "forehead": ell(cx, brow_y - 0.105 * fh, 0.42 * fw, 0.110 * fh),
        # 川字纹：两眉之间
        "glabella": ell(cx, brow_y - 0.020 * fh, 0.09 * fw, 0.040 * fh),
        # 鱼尾纹：左右眼外角向外
        "crow": np.maximum(
            ell(ldm[0, 0] + 0.055 * fw, eye_y, 0.075 * fw, 0.050 * fh),
            ell(ldm[32, 0] - 0.055 * fw, eye_y, 0.075 * fw, 0.050 * fh),
        ),
        # 法令纹：鼻翼到嘴角的斜带
        "nasolabial": np.maximum(
            band((ldm[56, 0], ldm[56, 1]), (ldm[84, 0], ldm[84, 1]), 0.055 * fw),
            band((ldm[61, 0], ldm[61, 1]), (ldm[103, 0], ldm[103, 1]), 0.055 * fw),
        ),
        # 嘴角纹：嘴角下方
        "marionette": np.maximum(
            ell(ldm[84, 0], ldm[84, 1] + 0.045 * fh, 0.07 * fw, 0.06 * fh),
            ell(ldm[103, 0], ldm[103, 1] + 0.045 * fh, 0.07 * fw, 0.06 * fh),
        ),
    }


def apply_skin(bgr, skin, ldm=None):
    """按固定顺序应用皮肤参数（含分区去皱）。"""
    out = bgr
    try:
        wrinkle = float(skin.get("wrinkle") or 0.0)
        smooth = float(skin.get("smooth") or 0.0)
        even = float(skin.get("even") or 0.0)
        whiten = float(skin.get("whiten") or 0.0)
    except Exception:
        return out
    if max(wrinkle, smooth, even, whiten) <= 0.0:
        return out

    # 1) 去皱：按区域权重衰减 1-10px 的纹理带
    regions = {}
    try:
        regions = {
            "forehead": float(skin.get("wrinkle_forehead") or 0.0),
            "glabella": float(skin.get("wrinkle_glabella") or 0.0),
            "crow": float(skin.get("wrinkle_crow") or 0.0),
            "nasolabial": float(skin.get("wrinkle_nasolabial") or 0.0),
            "marionette": float(skin.get("wrinkle_marionette") or 0.0),
        }
    except Exception:
        regions = {}
    if wrinkle > 0.0 or any(v > 0.0 for v in regions.values()):
        f = out.astype(np.float32)
        h_img, w_img = f.shape[:2]
        wmap = np.full((h_img, w_img), max(0.0, min(1.0, wrinkle)), dtype=np.float32)
        if ldm is not None and any(v > 0.0 for v in regions.values()):
            masks = _region_masks(h_img, w_img, ldm)
            for key, val in regions.items():
                if val > 0.0 and key in masks:
                    wmap = np.maximum(wmap, masks[key] * min(1.0, val))
        wmap = np.clip(wmap, 0.0, 1.0)
        # 「填沟」：low 用大核跨过皱纹但保留肤色走向，diff>0 即为局部凹陷
        sigma = float(np.clip(w_img / 400.0, 3.0, 7.5))     # 核随图宽自适应
        low = cv2.GaussianBlur(f, (0, 0), sigma)
        diff = low - f
        t = np.clip(diff / 4.0, 0.0, 1.0)                       # 浅纹也能补满，深纹饱和
        guard = np.clip(1.0 - (diff - 48.0) / 70.0, 0.0, 1.0)   # 镜框/眼线等极强边不碰
        out = np.clip(f + diff * t * guard * wmap[..., None], 0, 255).astype(np.uint8)

    # 2) 磨皮：整体柔化（比去皱更广、更柔）
    if smooth > 0.0:
        s = max(0.0, min(1.0, smooth))
        blur = cv2.bilateralFilter(out, 11, int(35 + 70 * s), 11)
        out = cv2.addWeighted(out, 1.0 - s, blur, s, 0)

    # 3) 肤色均匀：只平滑色度通道，保留亮度结构
    if even > 0.0:
        e = max(0.0, min(1.0, even))
        ycc = cv2.cvtColor(out, cv2.COLOR_BGR2YCrCb)
        for ch in (1, 2):
            sm = cv2.GaussianBlur(ycc[:, :, ch], (0, 0), 9)
            ycc[:, :, ch] = cv2.addWeighted(ycc[:, :, ch], 1.0 - e, sm, e, 0)
        out = cv2.cvtColor(ycc, cv2.COLOR_YCrCb2BGR)

    # 4) 提亮美白：LAB 提亮 + 轻微降饱和
    if whiten > 0.0:
        w2 = max(0.0, min(1.0, whiten))
        lab = cv2.cvtColor(out, cv2.COLOR_BGR2LAB).astype(np.float32)
        lab[:, :, 0] = np.clip(lab[:, :, 0] + 22.0 * w2, 0, 255)
        out = cv2.cvtColor(lab.astype(np.uint8), cv2.COLOR_LAB2BGR)

    # 5) 纹理合成去皱（覆盖 1 的填沟结果：沟内换成上下方向最近的健康皮肤像素）
    if wrinkle > 0.0 or any(v > 0.0 for v in regions.values()):
        wmap2 = np.full((out.shape[0], out.shape[1]), max(0.0, min(1.0, wrinkle)), np.float32)
        masks2 = _region_masks(out.shape[0], out.shape[1], ldm) if ldm is not None else {}
        for k2, v2 in regions.items():
            if k2 in masks2 and v2 > 0.0:
                wmap2 = np.maximum(wmap2, masks2[k2] * float(v2))
        wmap2 = np.clip(wmap2, 0.0, 1.0)
        sg = float(np.clip(out.shape[1] / 400.0, 3.0, 7.5))
        g2 = cv2.cvtColor(out, cv2.COLOR_BGR2GRAY).astype(np.float32)
        low2 = cv2.GaussianBlur(g2, (0, 0), sg)
        gro = cv2.dilate(((low2 - g2) > 3.0).astype(np.uint8),
                         np.ones((3, 3), np.uint8)) > 0
        hsv2 = cv2.cvtColor(out, cv2.COLOR_BGR2HSV)
        sk2 = cv2.dilate(((((hsv2[..., 0] < 25) | (hsv2[..., 0] > 160))
                           & (hsv2[..., 1] > 12) & (hsv2[..., 2] > 50)).astype(np.uint8)),
                         np.ones((9, 9), np.uint8)) > 0
        todo2 = gro & sk2 & (wmap2 > 0.2)
        if todo2.any():
            f2 = out.astype(np.float32)
            for _round in range(2):
                done2 = np.zeros_like(todo2)
                for st in range(2, 35, 2):
                    for si in (1, -1):
                        of = si * st
                        src2 = np.roll(f2, of, axis=0)
                        ok2 = np.roll(~todo2, of, axis=0)
                        tk = todo2 & ~done2 & ok2
                        if tk.any():
                            a2 = wmap2[tk][..., None]
                            f2[tk] = f2[tk] * (1 - a2) + src2[tk] * a2
                            done2 |= tk
            rest2 = todo2 & ~done2
            if rest2.any():
                lowc2 = cv2.GaussianBlur(f2, (0, 0), sg)
                f2[rest2] += (lowc2 - f2)[rest2] * 0.8
            out = np.clip(f2, 0, 255).astype(np.uint8)

    return out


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
    ldm_all = np.asarray(results, dtype=np.float32)[:, :2].copy()
    return trans_params, im224, ldm_all


def subdivide_mesh(v, f, attrs=None):
    """一次中点细分；attrs 里每个 (N,k) 数组会同步做中点插值。

    返回 (nv, nf, nattrs)。
    """
    vs = np.asarray(v, dtype=np.float32)
    nv = [vs[i] for i in range(vs.shape[0])]
    nattr = [np.asarray(a, dtype=np.float32).copy()
             for a in (attrs if attrs is not None else [])]
    for a in nattr:
        if a.ndim == 1:
            raise ValueError("attrs 需为 2D")
    cache = {}

    def mid(i, j):
        key = (i, j) if i < j else (j, i)
        idx = cache.get(key)
        if idx is None:
            idx = len(nv)
            nv.append((vs[i] + vs[j]) * 0.5)
            for arr in nattr:
                arr = np.vstack([arr, (arr[i] + arr[j]) * 0.5])
            cache[key] = idx
        return idx

    # nattr 需要在 mid 内增长，改用可变列表
    sized = len(nv)

    def mid2(i, j):
        key = (i, j) if i < j else (j, i)
        idx = cache.get(key)
        if idx is None:
            idx = len(nv)
            nv.append((vs[i] + vs[j]) * 0.5)
            for k in range(len(nattr)):
                nattr[k] = np.vstack([nattr[k], (nattr[k][i] + nattr[k][j]) * 0.5])
            cache[key] = idx
        return idx

    nf = []
    for t in np.asarray(f):
        a, b, c = int(t[0]), int(t[1]), int(t[2])
        ab, bc, ca = mid2(a, b), mid2(b, c), mid2(c, a)
        nf.append([a, ab, ca])
        nf.append([ab, b, bc])
        nf.append([ca, bc, c])
        nf.append([ab, bc, ca])
    return np.asarray(nv, dtype=np.float32), np.asarray(nf, dtype=np.int32), nattr



def bfm_colors(alpha_np, model, device):
    """书里的 BFM 纹理：u_alb + alb @ delta，再叠 SH 光照。返回 (N,3) uint8。"""
    a = torch.tensor(np.asarray(alpha_np, dtype=np.float32), device=device).reshape(1, -1)
    d = model.split_alpha(a)
    with torch.no_grad():
        shape = model.compute_shape(d["id"], d["exp"])
        rot = model.compute_rotation(d["angle"])
        norm = model.compute_norm(shape @ rot)
        albedo = model.compute_albedo(d["alb"])
        tex = model.compute_texture(albedo, norm, d["sh"])
    return (tex[0].clamp(0, 1).cpu().numpy() * 255.0).astype(np.uint8)


def sample_colors_v2d(v2d, ori_img, trans):
    """Sample colors from the original image."""
    if not torch.is_tensor(v2d):
        v2d = torch.from_numpy(np.asarray(v2d, dtype=np.float32))
    v2d = v2d.to(ori_img.device)
    w0, h0, s_tr, tx, ty = (float(trans[i]) for i in range(5))
    left = w0 * s_tr / 2 - 112 + (tx - w0 / 2) * s_tr
    up = h0 * s_tr / 2 - 112 + (h0 / 2 - ty) * s_tr
    ox = ((v2d[:, 0] + left) / s_tr).clamp(0, ori_img.shape[1] - 1)
    oy = (((223.0 - v2d[:, 1]) + up) / s_tr).clamp(0, ori_img.shape[0] - 1)
    col = bilinear_interpolate(ori_img, ox, oy)
    return (col.clamp(0.0, 1.0) * 255.0).to(torch.uint8).cpu().numpy()


def colors_from_camera(v3d_np, model, ori_img, trans):
    """相机空间顶点 → 投影回原图逐点采样颜色。"""
    vt = torch.from_numpy(np.array(v3d_np, dtype=np.float32, copy=True)).unsqueeze(0)
    vt = vt.to(model.device)
    with torch.no_grad():
        v2d = model.to_image(vt.clone())
        w0, h0, s_tr, tx, ty = (float(trans[i]) for i in range(5))
        left = w0 * s_tr / 2 - 112 + (tx - w0 / 2) * s_tr
        up = h0 * s_tr / 2 - 112 + (h0 / 2 - ty) * s_tr
        ox = ((v2d[0, :, 0] + left) / s_tr).clamp(0, ori_img.shape[1] - 1)
        oy = ((v2d[0, :, 1] + up) / s_tr).clamp(0, ori_img.shape[0] - 1)
        col = bilinear_interpolate(ori_img, ox, oy)
    return (col.clamp(0.0, 1.0) * 255.0).to(torch.uint8).cpu().numpy()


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


def _render_frame(verts, tri, colors, res, yaw, pitch, cz):
    from util.cpu_renderer import MeshRenderer_cpu

    FOV = 2 * np.arctan(112.0 / 1015) * 180 / np.pi
    renderer = MeshRenderer_cpu(
        rasterize_fov=FOV, znear=5.0, zfar=15.0, rasterize_size=res
    )
    a = np.deg2rad(float(yaw))
    ca, sa = np.cos(a), np.sin(a)
    x = verts[:, 0]
    y = verts[:, 1]
    dz0 = verts[:, 2] - cz
    x1 = x * ca - dz0 * sa
    z1 = x * sa + dz0 * ca
    b = np.deg2rad(float(pitch))
    cb, sb = np.cos(b), np.sin(b)
    y2 = y * cb - z1 * sb
    z2 = y * sb + z1 * cb
    v2 = np.stack([x1, y2, z2 + cz], axis=1).astype(np.float32)
    with torch.no_grad():
        _m, _d, img, _ = renderer(
            torch.from_numpy(v2).unsqueeze(0),
            torch.from_numpy(tri),
            torch.from_numpy(colors).unsqueeze(0),
        )
    arr = (img[0].clamp(0, 1).permute(1, 2, 0).cpu().numpy() * 255).astype(np.uint8)
    m = _m[0, 0].cpu().numpy()
    alpha = np.clip(m * 1.0, 0, 1)
    rgba = np.dstack([arr, (alpha * 255).astype(np.uint8)])
    buf = io.BytesIO()
    Image.fromarray(rgba, mode="RGBA").save(buf, format="WEBP", quality=82, method=4)
    return base64.b64encode(buf.getvalue()).decode()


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
    subdiv = max(0, min(3, int(body.get("subdiv") or 2)))
    skin = body.get("skin") or {}
    params = body.get("params")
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
                    alpha = np.asarray(params, dtype=np.float32).reshape(-1)[:257]
                else:
                    alpha = model.net_recon(im224)[0].detach().cpu().numpy()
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
            "params": [float(x) for x in np.asarray(alpha).reshape(-1)],
            "groups": GROUPS,
        }

        if body.get("stream"):
            center = (int(pitch_n) // 2) * int(yaw_n) + (int(yaw_n) // 2)
            order = [center] + [i for i in range(len(pairs)) if i != center]

            def gen():
                yield json.dumps({"meta": meta}, ensure_ascii=False) + "\n"
                for i in order:
                    yw, p = pairs[i]
                    b64 = _render_frame(verts, tri, colors, res, yw, p, cz)
                    yield json.dumps({"i": i, "img": b64}, ensure_ascii=False) + "\n"

            return Response(stream_with_context(gen()), mimetype="application/x-ndjson")

        meta["images"] = [
            _render_frame(verts, tri, colors, res, yw, p, cz) for (yw, p) in pairs
        ]
        return jsonify(meta)
    except Exception as exc:
        traceback.print_exc()
        return jsonify({"ok": False, "error": str(exc)}), 500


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
