# -*- coding: utf-8 -*-
"""2D 皮肤三项：磨皮 / 肤色均匀 / 提亮美白。

去皱交给 retouch.py 的 LaMa。这里的共同约束是「只动皮肤」：所有效果都乘一张
HSV 肤色掩码，眼睛、嘴唇、眉毛、背景不受影响。

相对旧实现的三处改进：
- 磨皮改频率分离（保边低频 + 按幅度软衰减高频），不再整图双边模糊，消除塑料感
- 美白走 LAB 的 S 曲线且限制在肤色区，不再给整图 L 通道加固定常数
- 参数按图像尺寸自适应，4K 图和 600px 图观感一致
"""
import cv2
import numpy as np


def _clamp01(x):
    return float(max(0.0, min(1.0, x)))


def skin_mask(bgr):
    """HSV 肤色掩码：闭运算补洞 → 开运算去噪 → 羽化，返回 (H, W, 1) float32。"""
    hsv = cv2.cvtColor(bgr, cv2.COLOR_BGR2HSV)
    h, s, v = hsv[..., 0], hsv[..., 1], hsv[..., 2]
    m = (((h < 25) | (h > 160)) & (s > 12) & (v > 45)).astype(np.uint8)

    h_img, w_img = bgr.shape[:2]
    k = max(3, int(round(min(h_img, w_img) / 100.0)) | 1)
    m = cv2.morphologyEx(m, cv2.MORPH_CLOSE, np.ones((k, k), np.uint8))
    m = cv2.morphologyEx(m, cv2.MORPH_OPEN, np.ones((3, 3), np.uint8))
    f = cv2.GaussianBlur(m.astype(np.float32), (0, 0), max(2.0, min(h_img, w_img) / 80.0))
    return np.clip(f, 0.0, 1.0)[..., None]


def _edge_low(f, sigma_s, sigma_r=0.10):
    """保边低频（OpenCV 自带 RECURS_FILTER），大 sigma_s 也不糊五官边缘。"""
    src = np.clip(f, 0, 255).astype(np.uint8)
    low = cv2.edgePreservingFilter(src, flags=cv2.RECURS_FILTER,
                                   sigma_s=float(sigma_s), sigma_r=float(sigma_r))
    return low.astype(np.float32)


def _smooth(f, strength, mask):
    """频率分离磨皮：压小幅度高频（毛孔/噪点），保留大幅度（轮廓/五官）。"""
    s = _clamp01(strength)
    h_img, w_img = f.shape[:2]
    scale = min(h_img, w_img) / 800.0
    low = _edge_low(f, sigma_s=max(9.0, 60.0 * scale), sigma_r=0.10)
    high = f - low
    amp = np.abs(high).mean(-1, keepdims=True)
    # 幅度 <6 视为皮肤纹理，>14 视为结构边缘
    soft = np.clip((amp - 6.0) / 8.0, 0.0, 1.0)
    keep = 1.0 - s * 0.90 * mask * (1.0 - soft)
    return low + high * keep


def _even(f, strength, mask):
    """只平滑色度（Cr/Cb），亮度结构原样保留。"""
    e = _clamp01(strength)
    h_img, w_img = f.shape[:2]
    sig = max(6.0, min(h_img, w_img) / 45.0)
    ycc = cv2.cvtColor(np.clip(f, 0, 255).astype(np.uint8), cv2.COLOR_BGR2YCrCb).astype(np.float32)
    w = e * mask[..., 0]
    for ch in (1, 2):
        sm = cv2.GaussianBlur(ycc[..., ch], (0, 0), sig)
        ycc[..., ch] = ycc[..., ch] * (1.0 - w) + sm * w
    return cv2.cvtColor(np.clip(ycc, 0, 255).astype(np.uint8), cv2.COLOR_YCrCb2BGR).astype(np.float32)


def _whiten(f, strength, mask):
    """LAB 的 L 走 S 曲线（中间调提亮、高光收敛），并轻微降饱和。"""
    w0 = _clamp01(strength)
    lab = cv2.cvtColor(np.clip(f, 0, 255).astype(np.uint8), cv2.COLOR_BGR2LAB).astype(np.float32)
    w = w0 * mask[..., 0]
    L = np.clip(lab[..., 0] / 255.0, 1e-4, 1.0)
    L2 = np.power(L, 1.0 / (1.0 + 0.55 * w0)) * 255.0
    lab[..., 0] = lab[..., 0] * (1.0 - w * 0.90) + L2 * (w * 0.90)
    lab[..., 1] *= (1.0 - 0.12 * w)
    lab[..., 2] *= (1.0 - 0.12 * w)
    return cv2.cvtColor(np.clip(lab, 0, 255).astype(np.uint8), cv2.COLOR_LAB2BGR).astype(np.float32)


def apply_skin(bgr, skin, ldm=None):
    """磨皮 → 均匀 → 美白，返回 uint8 BGR。ldm 预留（去皱在 retouch.py）。"""
    try:
        smooth = _clamp01(float((skin or {}).get("smooth") or 0.0))
        even = _clamp01(float((skin or {}).get("even") or 0.0))
        whiten = _clamp01(float((skin or {}).get("whiten") or 0.0))
    except (TypeError, ValueError):
        return bgr
    if smooth <= 0.0 and even <= 0.0 and whiten <= 0.0:
        return bgr

    f = bgr.astype(np.float32)
    mask = skin_mask(bgr)
    if smooth > 0.0:
        f = _smooth(f, smooth, mask)
    if even > 0.0:
        f = _even(f, even, mask)
    if whiten > 0.0:
        f = _whiten(f, whiten, mask)
    return np.clip(f, 0, 255).astype(np.uint8)


def is_ready():
    return True
