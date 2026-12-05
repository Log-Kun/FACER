# -*- coding: utf-8 -*-
"""LaMa 局部修复：13 个细粒度部位，支持左右拆分，按各自强度混合。

对外接口：
  build_part_mask(ldm, h, w, part) -> uint8 mask
  retouch(bgr, ldm, weights, feather, brighten, skin) -> (out_bgr, info)

部位命名（part）：
  forehead_up / forehead_mid / forehead_low     额头三横带（上→下）
  glabella_left / glabella_right                眉间（川字纹）
  crow_left / crow_right                        鱼尾纹
  under_eye_left / under_eye_right              泪沟
  nasolabial_left / nasolabial_right            法令纹
  marionette_left / marionette_right            嘴角纹（木偶纹）
"""
import threading

import cv2
import numpy as np
from PIL import Image

from skin import apply_skin  # noqa: E402

_LOCK = threading.Lock()
_LAMA = None

# 13 个基础部位（不含左右）
_BASES = ("forehead_up", "forehead_mid", "forehead_low",
          "glabella", "crow", "under_eye", "nasolabial", "marionette")
_SIDES = ("left", "right")


def get_lama():
    global _LAMA
    with _LOCK:
        if _LAMA is None:
            from simple_lama_inpainting import SimpleLama
            _LAMA = SimpleLama()
    return _LAMA


def is_ready():
    return _LAMA is not None


def _blank(h, w):
    return np.zeros((h, w), np.uint8)


def _feather(m, k=13):
    k = int(max(3, k)) | 1
    return cv2.GaussianBlur(m, (k, k), 0)


def _bezier(p0, p1, p2, n=60):
    t = np.linspace(0.0, 1.0, n).reshape(-1, 1)
    return ((1 - t) ** 2 * p0 + 2 * (1 - t) * t * p1 + t ** 2 * p2).astype(np.int32)


def _face_box(ldm, w, h):
    xs, ys = ldm[:, 0], ldm[:, 1]
    cx = float(np.mean(xs))
    return xs.min(), xs.max(), ys.min(), ys.max(), cx


def _ellipse(mask, cx, cy, rx, ry, ang=0.0):
    cv2.ellipse(mask, (int(cx), int(cy)), (max(1, int(rx)), max(1, int(ry))),
                ang, 0, 360, 255, -1)


def _make_mask(ldm, h, w, base):
    """不含左右的基础部位 mask（0/255）。

    关键：3DDFA 的 106 点里没有发际线点，ldm 的最高处就是眉毛上缘，
    所以额头三带必须从 brow_y 往上推，而不是往下。
    """
    m = _blank(h, w)
    x0, x1, y0, y1, cx = _face_box(ldm, w, h)
    fw = max(20.0, x1 - x0)
    fh = max(20.0, y1 - y0)
    brow_y = float(y0)                     # 眉毛上缘（= 点集最高处）
    eyeL = ldm[67:74].mean(axis=0)         # 左眼中心
    eyeR = ldm[75:82].mean(axis=0)         # 右眼中心
    lip = ldm[84:104]
    lipL = lip[int(np.argmin(lip[:, 0]))]  # 左嘴角
    lipR = lip[int(np.argmax(lip[:, 0]))]  # 右嘴角
    nose = ldm[55:63]
    noseL = nose[int(np.argmin(nose[:, 0]))]
    noseR = nose[int(np.argmax(nose[:, 0]))]

    if base.startswith("forehead_"):
        top = max(4.0, brow_y - 0.40 * fh)     # 额头真实上界（发际线附近）
        bottom = brow_y - 0.010 * fh          # 停在眉毛上方，下沿交给羽化
        bx0 = float(ldm[33:47, 0].min()) - 0.03 * fw
        bx1 = float(ldm[33:47, 0].max()) + 0.03 * fw
        band = (bottom - top) / 3.0
        idx = {"forehead_up": 0, "forehead_mid": 1, "forehead_low": 2}[base]
        ya = int(top + idx * band)
        yb = int(min(bottom, top + (idx + 1) * band + 2))
        cv2.rectangle(m, (int(bx0), ya), (int(bx1), max(ya + 2, yb)), 255, -1)
        return m

    if base == "glabella":
        _ellipse(m, cx, brow_y + 0.040 * fh, 0.105 * fw, 0.075 * fh)
        return m

    if base == "crow":
        for ex, ey, sgn in ((float(eyeL[0]), float(eyeL[1]), -1.0),
                            (float(eyeR[0]), float(eyeR[1]), 1.0)):
            _ellipse(m, ex + sgn * 0.095 * fw, ey, 0.085 * fw, 0.055 * fh)
        return m

    if base == "under_eye":
        for ex, ey in ((float(eyeL[0]), float(eyeL[1])), (float(eyeR[0]), float(eyeR[1]))):
            _ellipse(m, ex, ey + 0.052 * fh, 0.105 * fw, 0.048 * fh)
        return m

    if base == "nasolabial":
        for p0, p2, sgn in ((noseL, lipL, -1.0), (noseR, lipR, 1.0)):
            p0 = p0.astype(np.float32)
            p2 = p2.astype(np.float32)
            mid = (p0 + p2) * 0.5
            ctrl = mid + np.array([sgn * 0.06 * fw, 0.03 * fh], np.float32)
            cv2.polylines(m, [_bezier(p0, ctrl, p2)], False, 255, 15)
        return m

    if base == "marionette":
        for p0, sgn in ((lipL, -1.0), (lipR, 1.0)):
            p0 = p0.astype(np.float32)
            p1 = p0 + np.array([sgn * 0.015 * fw, 0.100 * fh], np.float32)
            ctrl = (p0 + p1) * 0.5 + np.array([sgn * 0.02 * fw, 0.0], np.float32)
            cv2.polylines(m, [_bezier(p0, ctrl, p1)], False, 255, 13)
        return m

    raise ValueError("unknown part: %s" % base)


def build_part_mask(ldm, h, w, part):
    """支持 xxx_left / xxx_right 后缀，返回 0/255 mask。"""
    part = str(part)
    side = None
    base = part
    for suf in _SIDES:
        if part.endswith("_" + suf):
            base = part[: -(len(suf) + 1)]
            side = suf
            break
    m = _make_mask(ldm, h, w, base)
    if side:
        _x0, _x1, _y0, _y1, cx = _face_box(ldm, w, h)
        xs = np.arange(w, dtype=np.float32)[None, :]
        half = (xs < cx) if side == "left" else (xs >= cx)
        m = (m * half).astype(np.uint8)
    return m


def retouch(bgr, ldm, weights, feather=21, brighten=0.02, skin=None):
    """按部位强度做局部修复；weights 里 <=0 的部位跳过。"""
    h, w = bgr.shape[:2]
    parts = {}
    union = _blank(h, w)

    for part, val in (weights or {}).items():
        try:
            strength = float(val)
        except (TypeError, ValueError):
            continue
        if strength <= 0:
            continue
        strength = min(1.0, strength)
        m = build_part_mask(ldm, h, w, part)
        if int(m.max()) == 0:
            continue
        m = _feather(m, feather)
        parts[part] = (m, strength)
        union = np.maximum(union, m)

    if not parts:
        try:
            out0 = apply_skin(bgr, skin, ldm)
        except Exception:
            out0 = bgr
        return out0, {"parts": [], "mask_px": 0, "skin": skin or {}}

    lama = get_lama()
    pil_in = Image.fromarray(cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB))
    pil_mask = Image.fromarray(union)
    res = lama(pil_in, pil_mask)

    filled = cv2.cvtColor(np.asarray(res), cv2.COLOR_RGB2BGR)
    if filled.shape[:2] != (h, w):
        filled = cv2.resize(filled, (w, h), interpolation=cv2.INTER_LINEAR)

    out = bgr.astype(np.float32)
    filled_f = filled.astype(np.float32)
    soft = cv2.bilateralFilter(filled, 9, 28, 28).astype(np.float32)
    for _part, (m, strength) in parts.items():
        a = (m.astype(np.float32) / 255.0)[..., None] * strength
        out = filled_f * a + out * (1.0 - a)
        # 填充后再轻度柔化，细纹（鱼尾/泪沟/木偶）才能看出来
        out = soft * (a * 0.75) + out * (1.0 - a * 0.75)
        out = out * (1.0 + brighten * a)

    out = np.clip(out, 0, 255).astype(np.uint8)
    try:
        out = apply_skin(out, skin, ldm)
    except Exception:
        pass
    info = {
        "parts": sorted(parts.keys()),
        "mask_px": int((union > 0).sum()),
        "weights": {k: v[1] for k, v in parts.items()},
    }
    return out, info
