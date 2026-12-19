#!/usr/bin/env python3
"""
server.py —— OTA 差分升级服务端（现场生成差分包）

★★ 本文件与调用它的打包脚本不在同一目录 —— 靠 _find_script() 自动探测。
   历史原因：本文件原属 `backend/tools/ota_server/server.py`，
   而打包脚本在 `backend/tools/`，靠 BASE_DIR/".." 找到。
   重构后打包脚本落在 `app/tools/`，写死的 ".." 就指错了位置
   （表现为一句 FileNotFoundError，毫无线索）。
   所以现在改成"试若干个候选路径 + 失败时打印全部试过的路径"。

目录结构（版本镜像库 + 最新版本文件，需自行准备）:
    tools/
    ├── server.py
    ├── latest.txt              # 当前最新版本号，如 "1.0.1"
    └── versions/
        ├── 1.0.0/uboot.img     # 各版本完整镜像（★ U-Boot 必需）
        ├── 1.0.0/boot.img
        ├── 1.0.0/rootfs.img
        ├── 1.0.1/uboot.img
        ├── 1.0.1/boot.img
        └── 1.0.1/rootfs.img

接口（设备端 ota_download 用 libcurl 直连）:
    GET /ota/latest                     → "1.0.1"（纯文本最新版本）
    GET /ota/diff?from=1.0.0            → 现场 bsdiff(1.0.0 → 最新) 生成差分包返回
                                           204 = from 已是最新
                                           404 = 库中没有 from 版本镜像
                                           500 = 生成失败（含"版本目录缺 uboot.img"）
    GET /ota/full?ver=1.0.0             → 全量包（差分失败回落用）
    GET /ota/full/1.0.0.bin             → 同上（路径式）

★★ U-Boot 参与每次升级（差分包也带）：
   所以 versions/<ver>/ **必须**有 uboot.img —— 差分缺它会让设备端
   一直报 NEED_FULL；全量缺它只是"U-Boot 不升"，但会打告警。

用法:
    python3 server.py [port]        # 默认 8000
    OTA_PRIV_KEY=app/lib/ota/keys/ota_private.pem python3 server.py 8100
    # 设备加密公钥缺失时可用 OTA_DEVICE_PUBKEY 指定；默认在签名私钥同目录
    # 或 app/lib/ota/keys/ota_device_public.pem 查找。
"""

import http.server
import socketserver
import os
import sys
import subprocess


# ===== 配置 =====
BASE_DIR = os.path.dirname(os.path.abspath(__file__))
VERSIONS_DIR = os.path.join(BASE_DIR, "versions")
LATEST_FILE = os.path.join(BASE_DIR, "latest.txt")
CACHE_DIR = os.path.join(BASE_DIR, ".cache")   # 差分缓存（同 from 只生成一次）
# 文件名带 enc 后缀：旧的明文包缓存不再被误用（设备端只收 RKOTA02）。
FULL_PKG_NAME = "ota_full_enc.bin"              # 全量包命名


def _find_file(name: str, extra_dirs=()) -> str:
    """在若干候选位置找一个文件，返回绝对路径；找不到返回 None

    ★ 为什么自动探测而不是写死相对路径：
      本文件与打包脚本的相对位置在两次目录重构里都变过
      （原 `backend/tools/ota_server/` → 现 `tools/`），
      写死 `BASE_DIR/".."` 的结果是文件找不到，而报错只是一句
      `FileNotFoundError`，看不出该去哪找。
      探测 + 失败时打印**试过的全部路径**，能让下一个踩到的人
      十秒定位，而不是翻文档猜布局。

    ★★ 候选顺序：extra_dirs（明确指定） > 同目录 > 上级目录。
      不是"越近越优先"：本仓库同时存在
        tools/build_ota_diff.py       （8月31日旧版，无 --uboot）
        app/tools/build_ota_diff.py   （当前权威，支持 --uboot）
      若同目录优先，会**静默选中旧版**，症状是"差分生成成功但包里
      没有 uboot_diff"，排查方向全错。所以由调用方用 extra_dirs
      显式指定权威位置，同目录只作为最后的兜底（自包含部署场景）。

    ★★ 发现多个副本时**必须告警**：重复脚本是最隐蔽的坑，
      因为"改了 A 却跑了 B"从现象上完全看不出。
    """
    cands = []
    for d in extra_dirs:
        cands.append(os.path.join(BASE_DIR, d, name))
    cands.append(os.path.join(BASE_DIR, name))          # 同目录（兜底）
    cands.append(os.path.join(BASE_DIR, "..", name))    # 旧布局

    hits = [c for c in cands if os.path.isfile(c)]
    if not hits:
        sys.stderr.write(f"[ota-server] ⚠️ 找不到 {name}，试过：\n")
        for c in cands:
            sys.stderr.write(f"              {os.path.abspath(c)}\n")
        return None

    if len(hits) > 1:
        sys.stderr.write(
            f"[ota-server] ⚠️ {name} 存在 {len(hits)} 个副本，"
            f"将使用第 1 个：\n")
        for i, c in enumerate(hits):
            sys.stderr.write(f"              {'← 使用' if i == 0 else '     '}"
                             f" {os.path.abspath(c)}"
                             f" ({os.path.getsize(c)} 字节)\n")
        sys.stderr.write(
            "              ★ 重复副本是隐蔽的坑：改了 A 却跑 B 从现象上看不出。\n"
            "                建议删掉不再使用的那份。\n")

    return os.path.abspath(hits[0])


# ★ 打包脚本：app/tools/ 是当前权威位置，优先于同目录的旧副本。
_AUTHORITATIVE_DIR = os.path.join("..", "app", "tools")

FULL_PKG_SCRIPT = _find_file("build_ota_pkg.py",
                             extra_dirs=(_AUTHORITATIVE_DIR,))
DIFF_PKG_SCRIPT = _find_file("build_ota_diff.py",
                             extra_dirs=(_AUTHORITATIVE_DIR,))


def _find_priv_key() -> str:
    """找 OTA 私钥（用于给生成的包签名）

    ★ 优先级：环境变量 OTA_PRIV_KEY > 常见位置探测。
      找不私有钥不等于失败 —— 生成未签名的包仍可用于开发调试，
      但**设备端会以"格式错误"拒绝**，所以必须显式告警。
    """
    env = os.environ.get("OTA_PRIV_KEY", "")
    if env and os.path.isfile(env):
        return os.path.abspath(env)

    # ★ 优先仓库当前权威位置 app/lib/ota/keys/；tools/keys/ 是 8 月旧布局，
    #   其中残留的旧私钥与当前内置公钥不一定配对，误用会让所有包验签失败。
    for rel in ("../app/lib/ota/keys/ota_private.pem",
                "keys/ota_private.pem",
                "../keys/ota_private.pem"):
        c = os.path.join(BASE_DIR, rel)
        if os.path.isfile(c):
            return os.path.abspath(c)

    return None


def _find_device_pubkey() -> str:
    """找设备加密公钥（PEM）。

    优先环境变量，其次签名私钥同目录，再次仓库常见位置。
    返回 None 时打包脚本会报“找不到设备加密公钥”，不会生成明文包。
    """
    env = os.environ.get("OTA_DEVICE_PUBKEY", "")
    if env and os.path.isfile(env):
        return os.path.abspath(env)

    cands = []
    key = _find_priv_key()
    if key:
        cands.append(os.path.join(os.path.dirname(key),
                                  "ota_device_public.pem"))
    cands.extend([
        os.path.join(BASE_DIR, "keys", "ota_device_public.pem"),
        os.path.join(BASE_DIR, "..", "app", "lib", "ota", "keys",
                     "ota_device_public.pem"),
        os.path.join(BASE_DIR, "..", "keys", "ota_device_public.pem"),
    ])
    for c in cands:
        if os.path.isfile(c):
            return os.path.abspath(c)
    return None


def get_latest_version() -> str:
    """读最新版本号"""
    try:
        with open(LATEST_FILE) as f:
            v = f.read().strip()
        return v
    except Exception:
        return ""


def version_dir(ver: str) -> str:
    return os.path.join(VERSIONS_DIR, ver)


def has_version(ver: str) -> bool:
    """该版本镜像是否齐全（boot+rootfs）"""
    d = version_dir(ver)
    return (os.path.isfile(os.path.join(d, "boot.img")) and
            os.path.isfile(os.path.join(d, "rootfs.img")))


def build_diff_pkg(from_ver: str, to_ver: str) -> str:
    """现场生成 from_ver → to_ver 差分包，返回缓存文件路径

    ★★ U-Boot 也参与差分（每次升级都必须带），所以 versions/<ver>/
       **必须**有 uboot.img —— 缺则无法生成差分包，抛异常让上层
       转全量（而不是生成一个不含 U-Boot 的包，那会静默停在旧 U-Boot）。
    """
    cache_f = os.path.join(CACHE_DIR, f"diff_enc_{from_ver}_to_{to_ver}.bin")
    if os.path.isfile(cache_f):
        return cache_f
    os.makedirs(CACHE_DIR, exist_ok=True)
    fd = version_dir(from_ver)
    td = version_dir(to_ver)

    # ★ 三个镜像都必须存在：uboot / boot / rootfs。
    #   U-Boot 缺任何一个都说明"这个版本目录不完整"，
    #   生成出来的差分包会缺 uboot_diff → 设备端一直报 NEED_FULL。
    for d, name in ((fd, from_ver), (td, to_ver)):
        u = os.path.join(d, "uboot.img")
        if not os.path.isfile(u):
            raise RuntimeError(
                f"版本 {name} 缺少 uboot.img —— 差分升级必须带 U-Boot"
                f"（请补 {u}）")

    cmd = ["python3", os.path.abspath(DIFF_PKG_SCRIPT),
           os.path.join(fd, "uboot.img"),
           os.path.join(fd, "boot.img"), os.path.join(fd, "rootfs.img"),
           os.path.join(td, "uboot.img"),
           os.path.join(td, "boot.img"), os.path.join(td, "rootfs.img"),
           from_ver, to_ver, cache_f]

    # ★★ 必须签名：差分包是"将要写入 uboot/boot/rootfs 的数据来源"，
    #   未签名的包设备端 ota_verify_pkg() 会以"格式错误"拒绝，
    #   升级永远失败且现象像"网络/包损坏"，排查方向会全错。
    #   原本这里漏了这一步（生成出来的包设备端必然拒收）。
    key = _find_priv_key()
    if key:
        cmd.append(key)
    else:
        # ★ 找不到私钥也照样生成 —— 便于开发期快速验证编排逻辑。
        #   但必须把"这个包设备端会拒收"说清楚，否则刷机时只剩困惑。
        sys.stderr.write(
            "[ota-server] ⚠️ 未找到 OTA 私钥（可设 OTA_PRIV_KEY 环境变量）\n"
              "             生成的差分包【未签名】，设备端会拒绝！\n"
              "             仅供开发期验证编排逻辑。\n")

    enc_key = _find_device_pubkey()
    if enc_key:
        cmd.append(enc_key)
    else:
        sys.stderr.write(
            "[ota-server] ⚠️ 未找到设备加密公钥（可设 OTA_DEVICE_PUBKEY）\n"
            "             请运行 app/tools/gen_ota_dev_key.sh\n")

    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"build diff failed: {r.stderr}")
    return cache_f


class OtaHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        sys.stderr.write(f"[ota-server] {self.client_address[0]} {fmt % args}\n")

    def _send_text(self, code, text, ctype="text/plain"):
        body = text.encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _send_file(self, path, support_range=True):
        """发文件（支持 Range 断点续传）"""
        fsize = os.path.getsize(path)
        start = 0
        end = fsize - 1
        rng = self.headers.get("Range")
        if support_range and rng and rng.startswith("bytes="):
            m = re.match(r"bytes=(\d+)-(\d*)", rng)
            if m:
                start = int(m.group(1))
                if m.group(2):
                    end = int(m.group(2))
                end = min(end, fsize - 1)
        length = end - start + 1
        self.send_response(206 if start > 0 else 200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(length))
        if start > 0:
            self.send_header("Content-Range",
                             f"bytes {start}-{end}/{fsize}")
            self.send_header("Accept-Ranges", "bytes")
        self.end_headers()
        with open(path, "rb") as f:
            f.seek(start)
            remaining = length
            while remaining > 0:
                chunk = f.read(min(1 << 16, remaining))
                if not chunk:
                    break
                self.wfile.write(chunk)
                remaining -= len(chunk)

    def do_GET(self):
        latest = get_latest_version()
        path = self.path.split("?")[0]
        query = {}
        if "?" in self.path:
            for kv in self.path.split("?", 1)[1].split("&"):
                if "=" in kv:
                    k, v = kv.split("=", 1)
                    query[k] = v

        # 1. 查最新版本
        if path == "/ota/latest":
            if not latest:
                self._send_text(500, "no latest")
            else:
                self._send_text(200, latest)
            return

        # 2. 差分升级包（按备槽版本 from 现场生成）
        if path == "/ota/diff":
            from_ver = query.get("from", "")
            if not from_ver or not has_version(from_ver):
                self._send_text(404, f"base version {from_ver} not in library")
                return
            if not latest or not has_version(latest):
                self._send_text(500, "latest version not ready")
                return
            if from_ver == latest:
                self._send_text(204, "already latest")
                return

            # ★ 版本库缺 uboot.img 时**不要**去调打包脚本：
            #   那会生成一个不含 uboot_diff 的包，设备端每次还原
            #   都会失败并回落全量（浪费一次下载 + 一段日志混淆）。
            #   直接 404 让设备端立刻转全量，并说清原因。
            for ver in (from_ver, latest):
                u = os.path.join(version_dir(ver), "uboot.img")
                if not os.path.isfile(u):
                    self._send_text(
                        404,
                        f"version {ver} missing uboot.img; "
                        f"diff would lack U-Boot → use full package")
                    return

            try:
                diff_f = build_diff_pkg(from_ver, latest)
                self._send_file(diff_f)
            except Exception as e:
                self._send_text(500, f"diff gen failed: {e}")
            return

        # 3. 全量包（回落用）
        if path == "/ota/full" or path.startswith("/ota/full/"):
            # 设备端 ota_server_full_url() 请求的是 /ota/full（不带 ?ver=）。
            # 只有 /ota/full 默认取 latest；路径式 /ota/full/<ver>.bin 仍按路径解析。
            ver = query.get("ver", "")
            if not ver:
                if path == "/ota/full":
                    ver = latest
                else:
                    ver = path.rsplit("/", 1)[-1].replace(".bin", "")
            if not has_version(ver):
                self._send_text(404, f"version {ver} not in library")
                return
            fd = version_dir(ver)
            pkg = os.path.join(fd, FULL_PKG_NAME)
            # 没有则用打包脚本现场打
            if not os.path.isfile(pkg):
                os.makedirs(fd, exist_ok=True)

                # ★★ U-Boot 也要打进全量包（每次升级都必须带）。
                #   build_ota_pkg.py 用 -- 风格参数，不是位置参数。
                cmd = ["python3", os.path.abspath(FULL_PKG_SCRIPT),
                       "--out", pkg,
                       "--boot", os.path.join(fd, "boot.img"),
                       "--rootfs", os.path.join(fd, "rootfs.img"),
                       "--version", ver, "--hw", "RV1126B"]

                u = os.path.join(fd, "uboot.img")
                if os.path.isfile(u):
                    cmd += ["--uboot", u]
                else:
                    # ★ 缺 U-Boot 不阻断全量：全量包只有 boot/rootfs
                    #   也能升级（设备端"包内无 uboot 则跳过"）。
                    #   但必须告警 —— 否则 U-Boot 会一直停在旧版本。
                    sys.stderr.write(
                        f"[ota-server] ⚠️ 版本 {ver} 缺 uboot.img，"
                        f"全量包将不含 U-Boot（U-Boot 不会升级）\n")

                # 签名（与差分包走同一套探测逻辑，避免两处不一致）
                key = _find_priv_key()
                if key:
                    cmd += ["--key", key]
                else:
                    sys.stderr.write(
                        f"[ota-server] ⚠️ 未找到 OTA 私钥，版本 {ver} 的"
                        f"全量包【未签名】，设备端会拒绝！\n")
                    cmd += ["--no-sign"]

                enc_key = _find_device_pubkey()
                if enc_key:
                    cmd += ["--enc-key", enc_key]
                else:
                    sys.stderr.write(
                        "[ota-server] ⚠️ 未找到设备加密公钥"
                        "（可设 OTA_DEVICE_PUBKEY）\n"
                        "             请运行 app/tools/gen_ota_dev_key.sh\n")

                r = subprocess.run(cmd, capture_output=True, text=True)
                if r.returncode != 0:
                    self._send_text(500, f"full pkg failed: {r.stderr}")
                    return
            self._send_file(pkg)
            return

        # 未知路径
        self._send_text(404, f"unknown path {self.path}")


def main():
    os.makedirs(CACHE_DIR, exist_ok=True)

    # ★★ stdout/stderr 都改行缓冲：否则服务被重定向到文件/管道时
    #   （nohup python3 server.py > log 2>&1 &，最常见的启动方式）
    #   Python 用**块缓冲**，输出要攒够 8KB 才落盘 ——
    #   现场排查时 tail 日志只能看到"nohup: 忽略输入"一行，
    #   启动横幅与告警全部"不存在"。
    #   我在端到端测试里实际踩到：缺失 U-Boot 的告警一条都没出现，
    #   包却已经生成完了。
    for _stream in (sys.stdout, sys.stderr):
        try:
            _stream.reconfigure(line_buffering=True)
        except Exception:
            pass   # 老版本 Python 没这方法，退化也无妨

    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8000

    with socketserver.ThreadingTCPServer(("", port), OtaHandler) as httpd:
        print(f"[ota-server] listening on :{port}")
        print(f"[ota-server] latest = {get_latest_version()}")
        print(f"[ota-server] 全量打包脚本 = {FULL_PKG_SCRIPT}")
        print(f"[ota-server] 差分打包脚本 = {DIFF_PKG_SCRIPT}")
        print(f"[ota-server] 版本库 = {VERSIONS_DIR}")
        print(f"[ota-server] 签名私钥 = {_find_priv_key() or '(未找到 → 生成未签名包，设备端会拒收)'}")

        # ★ 打包脚本缺失时直接报错退出，而不是等到第一个请求才失败：
        #   服务"看起来在跑"但所有升级都失败，是最难排查的状态。
        if FULL_PKG_SCRIPT is None or DIFF_PKG_SCRIPT is None:
            sys.stderr.write(
                "[ota-server] ★★ 打包脚本缺失，无法生成任何升级包。\n"
                "             请把 build_ota_pkg.py / build_ota_diff.py 放到\n"
                "             app/tools/ 或本脚本同目录。\n")
            sys.exit(1)

        httpd.serve_forever()


if __name__ == "__main__":
    main()
