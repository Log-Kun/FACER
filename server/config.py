# -*- coding: utf-8 -*-
"""FACER-server 的公共依赖：环境兼容、常量、参数布局、全局状态。

这个模块必须在其它模块之前 import：它在导入期做了三件事
  1. 选一个可写临时目录（否则 torch 导入会炸）
  2. 给 mtcnn 打桩（3DDFA 的 face_box 会无条件 import 它）
  3. 覆写 torch.load 的 weights_only（旧权重需要 False）
"""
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
import retouch as rt  # noqa: E402  局部修复（LaMa）
from model.recon import face_model, bilinear_interpolate  # noqa: E402

# ---------------------------------------------------------------- 参数布局
# 官方 3DDFA-V3 的 alpha 是 257 维：id 80 / exp 64 / alb 80 / angle 3 / sh 27 / trans 3。
# 其中 alb[144:224] 只在背面顶点（原图采不到色的地方）作为 PCA 兜底起作用，正面全部由
# 原图投影采样覆盖，改它看不出任何变化。所以对外标准砍掉这 80 维、只暴露 177 维：
#   id 0:80 / exp 80:144 / angle 144:147 / sh 147:174 / trans 174:177
# 服务端用 ALPHA177_TO_257 还原成官方排列，alb 段由 STATE["alb_base"] 补齐。
ID_IDX = list(range(0, 80))
EXP_IDX = list(range(80, 144))
ALB_IDX = list(range(144, 224))
ANGLE_IDX = [224, 225, 226]
SH_IDX = list(range(227, 254))
TRANS_IDX = [254, 255, 256]

# 177 维（对外）→ 257 维（官方）的下标映射
ALPHA177_TO_257 = ID_IDX + EXP_IDX + ANGLE_IDX + SH_IDX + TRANS_IDX
assert len(ALPHA177_TO_257) == 177, len(ALPHA177_TO_257)
N_ALPHA = 177

GROUPS = [
    # start 是 177 维坐标（alb 段已移除），与上面 ALPHA177_TO_257 的分段一致。
    # range = 滑条默认 ± 幅度；range_head 用于前 head 维（主成分方差大，可拖更远）
    # 边界取自 docs/PARAMETERS.md「推荐的参数边界」
    {"key": "id", "label": "身份 / 脸型 (shape)", "start": 0, "count": 80,
     "range": 2.9, "range_head": 4.3, "head": 20},
    {"key": "exp", "label": "表情 (expression)", "start": 80, "count": 64,
     "range": 1.5, "range_head": 3.0, "head": 20},
    {"key": "angle", "label": "姿态 pitch / yaw / roll (pose, 弧度)", "start": 144, "count": 3, "range": 0.5},
    {"key": "sh", "label": "光照 (spherical harmonics)", "start": 147, "count": 27, "range": 0.6},
    {"key": "trans", "label": "平移 X / Y / Z (translation)", "start": 174, "count": 3, "range": 0.5},
]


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

def decode_data_url(data_url):
    if "," in data_url:
        data_url = data_url.split(",", 1)[1]
    raw = base64.b64decode(data_url)
    return Image.open(io.BytesIO(raw)).convert("RGB")

# 让 `from config import *` 也能拿到下划线开头的内部函数
__all__ = [n for n in dir() if not n.startswith("__")]
