# 3DDFA-V3 本地部署说明（Windows / RTX 5070 Ti）

## 结论

可以部署，已经跑通：单张图重建出 35709 顶点 / 70789 面的 3D 人脸，输出关键点、贴图渲染图和可导入 Blender 的 obj。

- GPU：RTX 5070 Ti Laptop 12GB（sm_120），torch 2.11.0+cu128 可用
- 推理：GPU（单张约 0.3–1 s）
- 渲染：**GPU（nvdiffrast 0.4.0）**，`util/nv_diffrast.MeshRenderer` 走 `RasterizeCudaContext`；CPU 版（`util/cython_renderer`）保留，`torch.cuda.is_available()` 为假时自动兜底
- CUDA Toolkit 13.0 用 pip 装进 `.venv`（不碰系统），`~/cuda13` 是拼出来的 `CUDA_HOME`，详见下面「GPU 渲染」一节

## 快速开始

```powershell
cd 3DDFA-V3

# 1) 最小验证：出 obj + 关键点 + 渲染图（推荐先跑这个）
.\.venv\Scripts\python.exe verify.py examples\1.jpg

# 2) 跑官方 demo：生成 npy / png / 带纹理 obj（自动切换 CPU 渲染）
.\.venv\Scripts\python.exe run_demo.py -i examples -s examples/demo_out
```

`verify.py` 输出到 `examples/results/`：

| 文件 | 内容 |
| --- | --- |
| `1.obj` | 3D 人脸网格（35709 顶点 / 70789 三角面，BFM 拓扑） |
| `1_landmarks.png` | 68 + 106 关键点叠在原图上 |
| `1_render_face.png` | 带纹理的 3D 渲染 |
| `1_render_shape.png` | 灰模渲染 |
| `1_render_all.png` | 原图 / 灰模 / 贴图 三联图 |

`run_demo.py` 每个子目录输出 `*.npy`（3DMM 参数）、`*.png`（可视化总图）、`*_extractTex.obj` / `*_pcaTex.obj`（带顶点颜色的模型，可用 Blender / MeshLab 打开）。

环境变量：`DEVICE=cpu` 强制 CPU 推理；`RENDERER=cpu`（run_demo 默认）强制 CPU 渲染。

## 这台机器上装了什么

- Python：`uv venv --python 3.10` → `.venv`（CPython 3.10.22，独立于系统 3.14）
- torch 2.11.0+cu128 / torchvision 0.26.0+cu128（PyTorch cu128 源）
- numpy 1.26.4、opencv-python 4.11、pillow、scipy、scikit-image、albumentations 1.3.1、torch-summary、cython、ninja
- 权重（`assets/`，共约 322 MB）：face_model.npy、net_recon.pth、large_base_net.pth、retinaface_resnet50_2020-07-20_old_torch.pth、similarity_Lm3D_all.mat
- CPU 渲染扩展：`util/cython_renderer/mesh_core_cython.cp310-win_amd64.pyd`（2600 KB）

重装依赖（换机器时）：

```powershell
uv venv --python 3.10 .venv
uv pip install --python .venv\Scripts\python.exe numpy==1.26.4 opencv-python==4.9.0.80 pillow scipy scikit-image albumentations==1.3.1 torch-summary cython ninja
uv pip install --python .venv\Scripts\python.exe torch torchvision --index-url https://download.pytorch.org/whl/cu128
```

重新编译 CPU 渲染器（只改 util/cython_renderer 时需要）：

```powershell
cd util\cython_renderer
..\..\.venv\Scripts\python.exe -m cython --cplus -3 mesh_core_cython.pyx -o mesh_core_cython.cpp
D:\mingw64\bin\g++.exe -shared -O3 -std=c++14 -DMS_WIN64 -D_USE_MATH_DEFINES `
  -I"C:\Users\syc\AppData\Roaming\uv\python\cpython-3.10-windows-x86_64-none\include" `
  -I"..\..\.venv\Lib\site-packages\numpy\core\include" `
  mesh_core_cython.cpp mesh_core.cpp `
  -L"C:\Users\syc\AppData\Roaming\uv\python\cpython-3.10-windows-x86_64-none\libs" -lpython310 `
  -static-libgcc -static-libstdc++ -o mesh_core_cython.cp310-win_amd64.pyd
```

## LaMa 修复模型（big-lama.pt，约 197 MB）

`retouch.py` 的 2D 局部修复走 `simple_lama_inpainting`，模型缓存在：

```
~/.cache/torch/hub/checkpoints/big-lama.pt
```

`weights/big-lama.pt` 是指向该文件的软链，不重复占 197 MB。

包内 `download_model()` 会在首次调用时自动从 GitHub release 拉取；国内网络慢时用镜像手动补（支持断点续传，重跑即可）：

```bash
mkdir -p ~/.cache/torch/hub/checkpoints
curl -L -C - -o ~/.cache/torch/hub/checkpoints/big-lama.pt \
  https://hf-mirror.com/smartywu/big-lama/resolve/main/big-lama.pt
ls -l ~/.cache/torch/hub/checkpoints/big-lama.pt   # 约 197 MB 才算下完
```

## GPU 渲染（nvdiffrast）

不做 apt 装 5 GB 的 `cuda-toolkit`，改用 pip 的拆分包，全部落在 `.venv` 内、不需要 root、`pip uninstall` 即可清除：

```bash
cd ~/FACER-server
.venv/bin/pip install nvidia-cuda-nvcc==13.0.88 nvidia-cuda-runtime==13.0.96 \
    nvidia-cuda-cccl nvidia-nvvm==13.0.88 nvidia-cuda-crt==13.0.88
```

版本必须与 `torch.version.cuda`（13.0）对齐。**`nvidia-nvvm` 和 `nvidia-cuda-crt` 一定要显式指定 13.0.88**：不指定的话 pip 会解析到最新的 13.5.x，它的 `cicc` 生成 PTX 9.5，而 `ptxas` 13.0 只认 9.0，编译时报
`ptxas fatal : Unsupported .version 9.5; current version is '9.0'`。

拼 `CUDA_HOME`（wheel 的布局不是标准 CUDA 目录）：

```bash
SP=.venv/lib/python3.10/site-packages/nvidia/cu13
mkdir -p ~/cuda13
ln -sfn $PWD/$SP/bin ~/cuda13/bin
ln -sfn $PWD/$SP/include ~/cuda13/include
ln -sfn $PWD/$SP/nvvm ~/cuda13/nvvm

mkdir -p ~/cuda13/lib64
for f in $PWD/$SP/lib/*.so*; do
    b=$(basename "$f"); ln -sfn "$f" ~/cuda13/lib64/"$b"
    case "$b" in *.so.*) s="${b%%.so.*}.so"; [ -e ~/cuda13/lib64/$s ] || ln -sfn "$f" ~/cuda13/lib64/"$s";; esac
done
```

`lib64` 里必须同时有 `libcudart.so.13` 和 `libcudart.so`——wheel 只给带版本号的那个，链接时会报 `cannot find -lcudart`。

编译：

```bash
export CUDA_HOME=~/cuda13 PATH=~/cuda13/bin:$PATH TORCH_CUDA_ARCH_LIST=12.0
.venv/bin/pip install --no-build-isolation --no-deps git+https://github.com/NVlabs/nvdiffrast.git
```

`TORCH_CUDA_ARCH_LIST=12.0` 对应 5070 Ti 的 sm_120，不设会编不出可用的 kernel。GitHub 拉取偶尔报
`RPC failed; curl 16 Error in the HTTP2 framing layer`，`git config --global http.version HTTP/1.1` 后重试即可。

验证：

```bash
.venv/bin/python -c "import nvdiffrast.torch as dr, torch; \
ctx=dr.RasterizeCudaContext(); print('OK', torch.cuda.get_device_name(0))"
```

注意 `RasterizeCudaContext` 是**线程局部**的，光栅必须在单一线程里调用（`bridge.py` 里只让编码走线程池）；同一个 renderer 实例被多线程并发使用在当前版本下没有崩，但不保证。

实测（res=1000，9×5=45 帧，subdiv=2）：CPU 串行 4.9 s → GPU 1.7 s；首帧 0.37 s → 0.27 s。

## 对上游代码做的 5 处改动（都在 `model/recon.py`，均为容错/兼容，不改算法）

1. `__init__` 里 renderer 创建包 `try/except`：失败时 `self.renderer = None`，推理仍能出 3DMM 参数与 obj。
2. `__init__` 里 `args.extractTex` 的 UV 渲染器同样包 `try/except`。
3. `forward()` 里 `if self.renderer is not None:` 才渲染，否则用零张量占位，避免整条链路因为渲染器缺失而中断。
4. 新增 `_safe_call()` / `_safe_render()`：CPU 渲染器收到 GPU 张量时自动 `.cpu()` 渲染再搬回，实现「GPU 推理 + CPU 渲染」。
5. `segmentation()`、`segmentation_visible()`、UV 渲染调用统一走 `_safe_call()`。

另外新增两个脚本：
- `verify.py`：最小验证（不依赖 mtcnn，自带 `torch.load` 兼容）
- `run_demo.py`：官方 demo 的兼容入口（mtcnn 占位、`weights_only=False`、默认 `RENDERER=cpu`、修正 Windows 路径分隔符）

## 已知限制

- GPU 渲染（nvdiffrast）未启用：需要 CUDA Toolkit 的 nvcc + MSVC 编译。当前 CPU 渲染单张约 1–3 s，够用。
- `torch.load` 需要 `weights_only=False`（官方权重含 numpy scalar）；`verify.py` / `run_demo.py` 已处理，直接 `python demo.py` 会报错。
- `face_box/__init__.py` 顶部无条件 `import mtcnn`，而本项目只用 retinaface；两个入口脚本已注入占位模块。
- 上游 demo 在 Windows 下有路径拼接 bug（`split('/')`），`run_demo.py` 通过规范化输入路径规避。

## 实测数据

| 项目 | 结果 |
| --- | --- |
| 单张重建（GPU） | 0.34 s（不含模型加载） |
| 单张全流程（含渲染） | 约 5–8 s |
| 两张图 + 模型加载 | 27 s |
| 网格规模 | 35709 顶点 / 70789 三角面 |
| 输入尺寸 | 任意，内部裁剪到 224×224 |
