# -*- coding: utf-8 -*-
"""3DDFA 重建：模型加载、人脸检测、257 维参数 → 顶点/颜色、单帧渲染。"""
from config import *  # noqa: F401,F403
from config import _pick_tmp, decode_data_url, CONF, STATE, LOCK  # noqa: F401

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
    ldm_all = np.asarray(results, dtype=np.float32)[:, :2].copy()
    return trans_params, im224, ldm_all

def subdivide_mesh(v, f, attrs=None):
    """一次中点细分（numpy 向量化）；attrs 里每个 (N,k) 数组同步做中点插值。

    旧版是 for 循环逐三角形处理，subdiv=2 时 226 万个面要 3 秒；
    这里用 np.unique 对边去重，同样拓扑，但整段是 C 层向量运算。
    """
    vs = np.asarray(v, dtype=np.float32)
    fs = np.asarray(f, dtype=np.int64).reshape(-1, 3)
    nv0 = vs.shape[0]

    # 三条边 (a,b)，用 min*N+max 做无向边的唯一键
    e = np.concatenate([fs[:, [0, 1]], fs[:, [1, 2]], fs[:, [2, 0]]], axis=0)
    e0 = np.minimum(e[:, 0], e[:, 1])
    e1 = np.maximum(e[:, 0], e[:, 1])
    key = e0 * (nv0 + 1) + e1
    uniq, inv = np.unique(key, return_inverse=True)     # uniq 已排序
    u0 = uniq // (nv0 + 1)
    u1 = uniq % (nv0 + 1)

    mids = (vs[u0] + vs[u1]) * 0.5
    nv = np.vstack([vs, mids]).astype(np.float32)

    nf_n = fs.shape[0]
    base = nv0
    ab = base + inv[0:nf_n]
    bc = base + inv[nf_n:2 * nf_n]
    ca = base + inv[2 * nf_n:3 * nf_n]
    nf = np.concatenate([
        np.stack([fs[:, 0], ab, ca], axis=1),
        np.stack([ab, fs[:, 1], bc], axis=1),
        np.stack([ca, bc, fs[:, 2]], axis=1),
        np.stack([ab, bc, ca], axis=1),
    ], axis=0).astype(np.int32)

    nattrs = []
    for a in (attrs or []):
        arr = np.asarray(a, dtype=np.float32)
        nattrs.append(np.vstack([arr, (arr[u0] + arr[u1]) * 0.5]))
    return nv, nf, nattrs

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

_RENDERERS = {}


def _renderer(res):
    """按 (device, res) 缓存光栅器：构造要算投影矩阵，没必要每帧重做。

    GPU 可用时走 nvdiffrast（util/nv_diffrast.MeshRenderer），否则退回 CPU 版。
    注意 nvdiffrast 的 CUDA context 是线程局部的，调用方必须固定在单线程里跑。
    """
    dev = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    key = (dev.type, res)
    r = _RENDERERS.get(key)
    if r is None:
        FOV = 2 * np.arctan(112.0 / 1015) * 180 / np.pi
        r = None
        if dev.type == "cuda":
            try:
                from util.nv_diffrast import MeshRenderer
                r = MeshRenderer(rasterize_fov=FOV, znear=5.0, zfar=15.0, rasterize_size=res)
            except Exception as exc:  # nvdiffrast 缺失/编译不匹配时退回 CPU
                print("[warn] nvdiffrast 不可用，退回 CPU 光栅：", exc, flush=True)
                dev = torch.device("cpu")
                key = (dev.type, res)
        if r is None:
            from util.cpu_renderer import MeshRenderer_cpu
            r = MeshRenderer_cpu(rasterize_fov=FOV, znear=5.0, zfar=15.0, rasterize_size=res)
        _RENDERERS[key] = r
    return r, dev


def _rot_vec(v, yaw, pitch):
    """只旋转不平移（法线用）。"""
    a = np.deg2rad(float(yaw))
    ca, sa = np.cos(a), np.sin(a)
    x1 = v[:, 0] * ca - v[:, 2] * sa
    z1 = v[:, 0] * sa + v[:, 2] * ca
    b = np.deg2rad(float(pitch))
    cb, sb = np.cos(b), np.sin(b)
    y2 = v[:, 1] * cb - z1 * sb
    z2 = v[:, 1] * sb + z1 * cb
    return np.stack([x1, y2, z2], axis=1).astype(np.float32)


def shadow_factor(v, L, pb=None, res=512, bias=0.002, soft=2, gamma=1.35):
    """光平面栅格化深度 → 每顶点受光系数 (0=被挡)。

    res/bias 决定对几何细节的敏感度；gamma>1 压暗过渡区，让鼻影、眼窝更硬。
    pb 是低模的 8 邻居索引；细分后顶点数变多，尺寸对不上就跳过平滑。
    """
    dev = v.device
    up = torch.tensor([0.0, 1.0, 0.0], device=dev)
    u = torch.cross(L.expand_as(up), up)
    if float(u.norm()) < 1e-3:
        u = torch.cross(L.expand_as(up), torch.tensor([1.0, 0.0, 0.0], device=dev))
    u = u / u.norm()
    w = torch.cross(L.expand_as(u), u)

    pu, pw, pd = v @ u, v @ w, v @ L
    iu = ((pu - pu.min()) / (pu.max() - pu.min() + 1e-6) * (res - 1)).long().clamp(0, res - 1)
    iw = ((pw - pw.min()) / (pw.max() - pw.min() + 1e-6) * (res - 1)).long().clamp(0, res - 1)
    idx = iw * res + iu

    depth = torch.full((res * res,), -1e9, device=dev)
    depth.scatter_reduce_(0, idx, pd, reduce="amax", include_self=True)   # 每格最靠近光源的深度
    lit = (pd >= depth[idx] - bias).float()
    if pb is not None and int(pb.max()) + 1 == int(lit.shape[0]):
        for _ in range(int(soft)):
            lit = 0.5 * lit + 0.5 * lit[pb].mean(1)
    return lit.clamp(0.0, 1.0) ** float(gamma)


def _raster(verts, tri, colors, res, yaw, pitch, cz, light=None):
    """单帧光栅化 → RGBA uint8 (H, W, 4)。必须由单一线程调用（nvdiffrast ctx 线程局部）。

    light 不为 None 时做「重打光 + 自阴影」：按 yaw/pitch 旋转法线，算
    Lambert × shadow，再按 ratio 调制顶点色，最后按 amount 与原色混合。
    ratio 归一化到可见区均值 1，保证整体亮度不变。
    """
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

    cols = colors
    if light is not None:
        amt = float(light.get("amount", 0.4))
        if "ratio" in light:
            # 光跟着转台：ratio 静态，直接调制，零逐帧开销
            cols = np.clip(colors * (1.0 - amt) + colors * light["ratio"] * amt,
                           0.0, 1.0).astype(np.float32)
        else:
            dev = light["dev"]
            n2 = torch.from_numpy(_rot_vec(light["normals"], yaw, pitch)).to(dev)
            v2t = torch.from_numpy(np.ascontiguousarray(v2)).to(dev)
            L = light["L"].to(dev)
            with torch.no_grad():
                lam = (n2 @ L).clamp(min=0)
                lit = shadow_factor(v2t, L, light["pb"])
                sn = light["amb"] + light["dif"] * lam * lit
                ratio = (sn / light["shade"].clamp(min=0.15)).clamp(0.45, 2.0)
                ratio = ratio / light["m0"].clamp(min=1e-3)   # 正面固定基准
            cols = colors * (1.0 - amt) + colors * ratio.cpu().numpy()[:, None] * amt
            cols = np.clip(cols, 0.0, 1.0).astype(np.float32)

    renderer, dev = _renderer(res)
    tv = torch.from_numpy(v2).unsqueeze(0).to(dev)
    tt = torch.from_numpy(np.ascontiguousarray(tri, dtype=np.int32)).to(dev)
    tc = torch.from_numpy(np.ascontiguousarray(cols, dtype=np.float32)).unsqueeze(0).to(dev)
    with torch.no_grad():
        _m, _d, img, _ = renderer(tv, tt, tc)

    arr = (img[0].clamp(0, 1).permute(1, 2, 0).cpu().numpy() * 255).astype(np.uint8)
    alpha = np.clip(_m[0, 0].cpu().numpy() * 1.0, 0, 1)
    return np.dstack([arr, (alpha * 255).astype(np.uint8)])


def _encode(rgba, quality=82, method=0):
    """RGBA → WebP base64。PIL 编码器会释放 GIL，适合丢线程池并行。"""
    buf = io.BytesIO()
    Image.fromarray(rgba, mode="RGBA").save(buf, format="WEBP", quality=quality, method=method)
    return base64.b64encode(buf.getvalue()).decode()


def _render_frame(verts, tri, colors, res, yaw, pitch, cz):
    """单帧（光栅+编码）便捷入口。"""
    return _encode(_raster(verts, tri, colors, res, yaw, pitch, cz))
