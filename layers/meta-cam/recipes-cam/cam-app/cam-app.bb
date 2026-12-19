# ==================================================================
# cam-app —— 摄像头项目自研应用（media_main + cam_mgr + ota_main）+ NPU 运行时
# ==================================================================
#
# ★★ 为什么用"预编译二进制"的方式，而不是在 Yocto 里编译源码：
#
#   app/Makefile 已经是一套完整、已验证的交叉编译流程
#   （含 FFmpeg/MPP/RKAIQ/RGA/libsrtp/opus/speexdsp 的头与库路径，
#     以及 -Werror 等纪律）。把它改写成一个 bitbake recipe 意味着：
#     · 要重写一遍全部依赖与路径（容易漏）
#     · app/Makefile 变成"只在 Yocto 之外用"，两套构建会漂移
#     · 开发循环变慢（每次改一行代码都要走 bitbake 的 parse/任务调度）
#
#   本项目当前的定位是"开发期"，先用预编译二进制把 rootfs 装对；
#   等要正式发布时再考虑改写成 recipe（那时也更需要可复现构建）。
#
# ★★ 为什么要显式装进 rootfs（而不是像以前那样手动 adb push）：
#
#   ① libcurl 的依赖链（libcurl4 → libidn2-0 → libunistring5）
#      必须由 Yocto 的依赖解析保证 —— 手动 push 时我逐个撞了三次
#      "cannot open shared object file"，每次都要解 ipk 手工建软链。
#   ② 固件必须自包含：烧完就能用，不依赖开发机在线。
#   ③ ota_main 尤其必须是固件的一部分 ——
#      它的用途是"设备升级自己"，若它还靠外部手动部署，
#      现场升级流程就断了一环。
#
# ★ 构建顺序（重要）：
#     先 make -C app          # 产出 build/media_main / build/cam_mgr / build/ota_main
#     再 bitbake core-image-minimal
#   本 recipe 会在 do_install 时检查文件存在，缺失则报清晰错误。
#
# ★★ 2026-11-15：本 recipe 的职责变了，写清楚以免误解：
#
#   【装进 rootfs 的】= 没有它们设备就不完整的东西：
#     · ota_main        设备升级自己 —— 若靠外部部署，升级链路就断了
#     · librknnrt.so     NPU 推理运行时（7.7MB）
#     · libmd_share.so   移动侦测 SDK（19KB）
#     · best.rknn       目标检测模型（4.8MB）
#
#   【不装进 rootfs 的】= media_main / cam_mgr：
#     它们按设计跑在 /userdata（见 MGR_MEDIA_BIN_DEFAULT /
#     init 脚本里的 BIN=/userdata/cam_mgr）。装两份会造成
#     "到底跑的是哪个"这种最难排查的问题。
#     ⇒ 由 app/tools/deploy_board.sh 推 /userdata。
#
#   ★ 以前这里装的是 cam_media —— 那个名字早已不存在于构建产物中，
#     而 bin/cam_media 是 10 月的旧二进制。它一直"成功"装进镜像，
#     导致镜像里带一份永远不被执行的旧程序。已删除。
# ==================================================================

SUMMARY = "Camera application and OTA upgrade tool for RV1126B IPC"
LICENSE = "CLOSED"
LIC_FILES_CHKSUM = ""

# ★ 这个 recipe 不下载源码，直接用工作区里已编译好的二进制。
#   SRC_URI 留空 + S 指向工作区 —— 避免 bitbake 去 fetch。
SRC_URI = ""
S = "${WORKDIR}"

# app/ 目录
#   本文件路径 = layers/meta-cam/recipes-cam/cam-app/cam-app.bb
#   往上 4 级：cam-app → recipes-cam → meta-cam → layers → 项目根
#   ★ 实测过：写 5 级会指到项目外的 app（少算了一层，报"缺少 ota_main"）
CAM_APP_DIR = "${THISDIR}/../../../../app"
CAM_BIN_DIR = "${CAM_APP_DIR}/build"

# ★ NPU 运行时与模型的位置：
#   · librknnrt.so  —— 从 RKNN 官方 runtime 取的 aarch64 预编译库（随仓库）
#   · libmd_share.so —— 移动侦测 SDK 的预编译库（随仓库）
#   · best.rknn     —— 双输出 YOLOv8 模型（不随公开仓库分发；构建前需自行提供，
#                       见 app/models/README.md）
CAM_RKNN_DIR    = "${CAM_APP_DIR}/third_party/rockchip_rknn/lib"
CAM_MD_DIR      = "${CAM_APP_DIR}/third_party/rockchip_md/lib"
CAM_MODEL_DIR   = "${CAM_APP_DIR}/models"

# ★★ GStreamer 运行时（vendored，1.24.13）
#
#   为什么必须 vendored 而不是用 Yocto 自带的 gstreamer recipe：
#
#     编译时用的是 **ALIENTEK SDK buildroot sysroot** 的 GStreamer 1.24.13
#     （见 app/Makefile 的 GST_SYSROOT），而 poky 里是 1.22.12。
#     GStreamer 1.x 虽然 ABI 稳定，但 1.24 新增的 API 在 1.22 里不存在 ——
#     换版本等于赌 media_main 没用过新 API。而且这条 WebRTC 链路是在
#     1.24 上实测跑通的，没有理由为了"用 Yocto 的包"重新冒一遍风险。
#
#   ⇒ 装 vendored 那份。它和编译时的头文件/库完全对应。
#
#   ⚠️ 来源：app/third_party/gst-runtime/（由 sync_gst_runtime.sh 从
#      出厂 rootfs 同步，项目内自包含，不依赖项目外路径）
CAM_GST_DIR     = "${CAM_APP_DIR}/third_party/gst-runtime"

# ★★ 运行时依赖：显式列出，并关掉 file-rdeps 检查。
#
#   这段是把两个坑都撞过之后才写对的，过程值得记下：
#
#   ❌ 尝试 1：只写 `RDEPENDS += "libcurl4"`
#      → `ERROR: Nothing RPROVIDES 'libcurl4'`
#        依赖解析阶段只认 recipe 的 PACKAGES（"libcurl"），
#        而 libcurl4 是 debian.bbclass 按 SONAME 重命名后的运行时名。
#
#   ❌ 尝试 2：把手写依赖全删掉，指望 file-rdeps 自动推导
#      → 一半成功一半失败：
#        · libavutil / libcrypto / libc / libm / libssl(openssl 系) 能映射
#          （它们的 shlib provider 在 build/tmp/pkgdata/*/shlibs2/ 里有记录）
#        · **libasound / librkaiq / librockchip_mpp / librga 映射不了**
#          → `but no providers found in RDEPENDS:cam-app? [file-rdeps]`
#
#      为什么后者映射不了：这些库的 recipe 是 **externalsrc**
#      （指向 SDK 私有源码，见各自 bbappend），它们的 shlibs2/*.list
#      没有被 populate —— 实测 `ls .../shlibs2/ | grep asound` 为空，
#      而 libavutil.list 内容正常。
#      → 不是我们写错，是那几类库在当前工程里**没有 provider 信息**。
#
#   ✅ 最终做法：
#      ① 显式列出全部 DT_NEEDED 对应的包（用 `readelf -d` 核过，见下）
#      ② 关掉 file-rdeps 检查（它对"无 provider 信息的库"必然误报，
#         而我们已经手工列全了，检查不再提供额外价值）
#
#   ★ 依赖清单来源（实测，不是猜的）：
#       readelf -d app/build/media_main | grep NEEDED
#       readelf -d app/build/ota_main  | grep NEEDED
#     → libavformat/libavcodec/libavutil、librga、libcurl、librockchip_mpp、
#       librkaiq、libsrtp2、libssl、libcrypto、libopus、libasound
#
#   ⚠️ 包名一律用 recipe 原名（不是 SONAME 重命名后的名字）：
#        libssl（非 libssl3）/ libopus（非 libopus0）/ libcurl（非 libcurl4）
RDEPENDS:${PN} += " \
    libcurl \
    libbz2 \
    libssl \
    libcrypto \
    libopus \
    libsrtp \
    libavformat \
    libavcodec \
    libavutil \
    rockchip-mpp \
    rockchip-librga \
    rockchip-rkaiq \
    alsa-lib \
"

# ★ 关掉 file-rdeps：理由见上（externalsrc 私有库没有 shlib provider 信息，
#   检查必然误报，而依赖已手工列全）。
#   ★ 只关这一项，其它 QA 检查（如 buildpaths / dev-so 等）保持开启 ——
#     不要用 INSANE_SKIP 一刀切，那会掩盖以后出现的真问题。
INSANE_SKIP:${PN} += "file-rdeps"

# ★★ 关掉 buildpaths 检查（cam-app-dbg 的 debug 信息里含构建时的绝对路径）。
#
#   为什么可以关：这是**我们已知且接受**的情况 ——
#   二进制是在开发机的 app/build 下编的（不是在 Yocto 的 TMPDIR 里），
#   DWARF 里必然记录 `${CAM_BIN_DIR}` 这种绝对路径。
#
#   影响：仅影响"可复现构建"（reproducible build）与调试体验，
#   不影响功能与安全。正式发布若要求可复现，应把 app 改成
#   Yocto recipe（那时构建路径由 Yocto 统一控制，检查自然通过）。
#
#   ★ 也可选择不装 dbg 包（`PACKAGE_DEBUG_SPLIT_STYLE`），
#     但调试信息对现场定位 crash 很有用，不值得为一条路径警告丢掉。
INSANE_SKIP:${PN}-dbg += "buildpaths"

do_install() {
    install -d ${D}${bindir}

    # ---- ota_main ----
    if [ ! -f "${CAM_BIN_DIR}/ota_main" ]; then
        bbfatal "缺少 ${CAM_BIN_DIR}/ota_main —— 请先执行：make -C ${CAM_APP_DIR}"
    fi
    install -m 0755 "${CAM_BIN_DIR}/ota_main" ${D}${bindir}/ota_main

    # ---- ★★ media_main + cam_mgr ----
    #
    # 这两个以前【不进 rootfs】，只靠 deploy_board.sh 推 /userdata。
    # 后果是：刷完固件设备不工作 —— 没有视频、没有 RTSP、没有 NPU，
    # cam_app init 只打一行 "not deployed yet" 就退出。
    # 换板、恢复出厂、换人接手，都必须先连开发机跑脚本。
    #
    # ⇒ 现在装进 rootfs，设备烧完即是可用状态。这是"固件自包含"的本义。
    #
    # ★ 开发迭代仍然可以更快：start_media_main.sh 会优先用
    #   /userdata/media_main（如果存在），所以推一个新二进制就能试，
    #   不必每次都刷固件。
    if [ ! -f "${CAM_BIN_DIR}/media_main" ]; then
        bbfatal "缺少 ${CAM_BIN_DIR}/media_main —— 请先执行：make -C ${CAM_APP_DIR}"
    fi
    install -m 0755 "${CAM_BIN_DIR}/media_main" ${D}${bindir}/media_main

    if [ ! -f "${CAM_BIN_DIR}/cam_mgr" ]; then
        bbfatal "缺少 ${CAM_BIN_DIR}/cam_mgr —— 请先执行：make -C ${CAM_APP_DIR}"
    fi
    install -m 0755 "${CAM_BIN_DIR}/cam_mgr" ${D}${bindir}/cam_mgr

    # ---- ★ cam_mgr 的启动脚本 ----
    #
    # 放在 ${datadir}/cam/ 而不是 /userdata/mgr/：
    #   rootfs 是只读 squashfs，脚本内容随固件版本走，不会被现场改坏。
    #   现场调参应该改 /userdata/mgr/mgr.conf（那个是配置，不是代码）。
    install -d ${D}${datadir}/cam
    if [ ! -f "${CAM_APP_DIR}/tools/board/start_media_main.sh" ]; then
        bbfatal "缺少 tools/board/start_media_main.sh"
    fi
    install -m 0755 "${CAM_APP_DIR}/tools/board/start_media_main.sh" \
        ${D}${datadir}/cam/start_media_main.sh

    # ---- ★ WebRTC 网页资源 ----
    #
    # 84KB，没理由不放固件。以前在 /userdata/wrtc/static，
    # 刷机后丢失 ⇒ 打开 http://<IP>:8000/ 得 404，而"设备能推流"
    # 这件事从表面上完全看不出问题。
    #
    # ⚠️ 里面有 srv.crt/srv.key（自签证书），那是**运行时生成**的，
    #    不在仓库里 —— 首次启动会自动生成到 /userdata/wrtc/。
    #    这里只装静态网页。
    if [ -d "${CAM_APP_DIR}/tools/net/wrtc/static" ]; then
        install -d ${D}${datadir}/cam/wrtc
        cp -a --no-preserve=ownership \
            "${CAM_APP_DIR}/tools/net/wrtc/static/." ${D}${datadir}/cam/wrtc/
    fi

    # ---- ★ NPU 推理运行时 ----
    #
    # 为什么放进 rootfs 而不是让部署脚本推 /userdata/lib:
    #   ① 它 7.7MB，是"运行环境"不是"业务代码"，跟 FFmpeg/MPP 同级；
    #   ② 刷完固件就能用，不依赖开发机在线；
    #   ③ rpath 里已经写了 /usr/lib（见 app/Makefile），装了就能找到。
    #
    # ⚠️ 缺了它的现象是 media_main **根本起不来**：
    #      error while loading shared libraries: librknnrt.so
    #    （不是"功能失效"，是 exec 就失败）—— 所以必须是硬错误。
    install -d ${D}${libdir}
    if [ ! -f "${CAM_RKNN_DIR}/librknnrt.so" ]; then
        bbfatal "缺少 ${CAM_RKNN_DIR}/librknnrt.so —— NPU 推理运行时"
    fi
    install -m 0755 "${CAM_RKNN_DIR}/librknnrt.so" ${D}${libdir}/librknnrt.so

    # ---- ★ 移动侦测 SDK ----
    # 同样由 media_main 直接链接，缺了也是 exec 失败。
    if [ ! -f "${CAM_MD_DIR}/libmd_share.so" ]; then
        bbfatal "缺少 ${CAM_MD_DIR}/libmd_share.so —— 移动侦测后端"
    fi
    install -m 0755 "${CAM_MD_DIR}/libmd_share.so" ${D}${libdir}/libmd_share.so

    # ---- ★ 目标检测模型（固件内置副本）----
    #
    #   路径与 media_config.h 的 MEDIA_NPU_MODEL_BUILTIN 必须一致。
    #   查找顺序是：/userdata/npu/best.rknn（现场覆盖）→ 这里的这份。
    #
    #   为什么两处都要有：
    #     · 固件这份保证"烧完就能用"，且 rootfs 只读 → 不会被误改；
    #     · /userdata 那份允许重训模型后不刷机就换。
    #
    #   ⚠️ 必须是【双输出】的模型。单输出的 int8 量化会把类别分全量化成 0，
    #      表现为"0 个框、无任何报错"。详见
    #      app/third_party/rockchip_rknn/README.md 的"量化陷阱"一节。
    install -d ${D}${datadir}/cam/npu
    if [ ! -f "${CAM_MODEL_DIR}/best.rknn" ]; then
        bbfatal "缺少 ${CAM_MODEL_DIR}/best.rknn —— 目标检测模型"
    fi
    install -m 0644 "${CAM_MODEL_DIR}/best.rknn" ${D}${datadir}/cam/npu/best.rknn

    # ================================================================
    # ★★ GStreamer 运行时（WebRTC 依赖）
    # ================================================================
    #
    # 这一段解决的是本次最大的遗留问题：应用依赖的运行时躺在 /userdata，
    # 而 /userdata 刷机时被格式化 ⇒ 固件不自包含。
    #
    # ★★ 为什么不装全部 76 个，而要跳过一批：
    #
    #   板子的 rootfs 已经有同名的库（由别的 recipe 提供，版本是
    #   Yocto 编的）。如果被出厂 rootfs 里的旧版本覆盖，会出现
    #   "同名库但版本更低" —— 这是最难查的一类故障：加载器报的是
    #   与真实原因无关的符号错误，而且症状出现在看似无关的地方
    #   （比如 libcurl 的依赖链坏掉，表现为 WebRTC 信令连不上）。
    #
    #   实测跳过清单（18 个文件 / 12 个 SONAME）：
    #     libasound.so.2      ← alsa-lib
    #     libblkid.so.1       ← util-linux
    #     libcrypto.so.3      ← openssl
    #     libgcc_s.so.1       ← base
    #     libidn2.so.0        ← 板子 0.4.0 > 出厂 0.3.8（板子更新）
    #     libopus.so.0        ← libopus
    #     librga.so.2         ← rockchip-librga
    #     libsrtp2.so.1       ← libsrtp
    #     libssl.so.3         ← openssl
    #     libstdc++.so.6      ← base
    #     libunistring.so.5   ← 板子 5.1.0 > 出厂 5.0.0（板子更新）
    #     libz.so.1           ← zlib
    #
    #   ★ 这些库的 SONAME 与 vendored 一致，GStreamer 插件按 SONAME
    #     链接，所以用板子那份完全兼容 —— 不需要"版本完全相同"。
    #
    #   ⚠️ 绝对不要在这里放 glibc 本体（libc/libm/libmvec）：
    #     出厂是 2.41、板子是 2.39，覆盖必然崩。
    #     （它们本来就不在 vendored 目录里，因为 sync 脚本已排除。）
    install -d ${D}${libdir}

    SKIP_RE="libasound\.so|libblkid\.so|libcrypto\.so|libgcc_s\.so|libidn2\.so|libopus\.so|librga\.so|libsrtp2\.so|libssl\.so|libstdc\+\+\.so|libunistring\.so|libz\.so"

    for f in "${CAM_GST_DIR}"/lib/*; do
        base="$(basename "$f")"
        if echo "$base" | grep -qE "^(${SKIP_RE})"; then
            continue
        fi
        # cp -a 保留软链（libgstapp-1.0.so.0 -> ...2413.0），
        # 用 install 会把软链展开成实体文件，体积翻倍。
        #
        # ⚠️ 必须 --no-preserve=ownership：vendored 文件属于开发机的
        #    uid 1000，Yocto 的 do_package 遇到"非 root 属主"会直接报
        #        KeyError: 'getpwuid(): uid not found: 1000'
        #    并中断打包（它把这种情况当成 host contamination）。
        cp -a --no-preserve=ownership "$f" "${D}${libdir}/"
    done

    # ---- 插件 ----
    #
    # 落在 ${libdir}/gstreamer-1.0 —— 这是 libgstreamer 编译时的
    # GST_PLUGIN_SYSTEM_PATH 默认值，**不需要设 GST_PLUGIN_PATH**。
    # 少一个环境变量就少一个"忘了设导致插件找不到"的坑。
    install -d ${D}${libdir}/gstreamer-1.0
    cp -a --no-preserve=ownership "${CAM_GST_DIR}"/gstreamer-1.0/*.so \
        "${D}${libdir}/gstreamer-1.0/"

    # ---- 插件扫描器 ----
    #
    # GStreamer 用它把插件扫描放到子进程里做（插件崩溃不会带死主进程）。
    # 默认路径是 $(libexecdir)/gstreamer-1.0/gst-plugin-scanner，
    # 但这是 **编译时** 的路径 —— vendored 那份是按 ALIENTEK 的 prefix
    # 编的，未必等于 Yocto 的 ${libexecdir}。
    # ⇒ 装到标准位置，并在启动脚本里显式设 GST_PLUGIN_SCANNER，
    #   两条路都铺上，避免"扫描器找不到"这种静默降级。
    install -d ${D}${libexecdir}/gstreamer-1.0
    install -m 0755 "${CAM_GST_DIR}/libexec/gst-plugin-scanner" \
        ${D}${libexecdir}/gstreamer-1.0/gst-plugin-scanner

    # ---- 命令行工具（排查用，共 156KB）----
    #
    # gst-inspect-1.0 是现场排查 WebRTC 的第一手工具
    # （确认 webrtcbin/nice/srtp 插件是否真的被加载）。
    # 省这点体积不值得让人在现场抓瞎。
    for t in gst-inspect-1.0 gst-launch-1.0; do
        if [ -f "${CAM_GST_DIR}/bin/$t" ]; then
            install -m 0755 "${CAM_GST_DIR}/bin/$t" "${D}${bindir}/$t"
        fi
    done

    # ---- ★ /etc/fw_version：本固件的版本号 ----
    #
    #   谁在用（唯一使用者是差分升级，但没有它差分就完全不能用）：
    #     ① 切槽前读它 → 记成"新备槽版本"，供下次差分当 base 依据
    #     ② 设备上报给服务端 → 服务端按 (备槽版本 → 最新) 生成差分包
    #
    #   为什么必须打进镜像（而不是运行时生成）：
    #     它是"这个固件是什么版本"的**固有属性**，与 rootfs 内容一一对应。
    #     运行时写会落在可写分区（/userdata），而 /userdata 在刷机时被格式化
    #     → 刷完就丢 → 设备不知道自己是哪个版本。
    #     放进只读的 squashfs 才与"固件版本"语义一致。
    #
    #   ★ 单一源头：app/VERSION —— 打包脚本与这里都读它。
    #     改版本号只改一个文件，避免"OTA 包说 1.0.2、设备说 1.0.1"这类漂移。
    if [ ! -f "${CAM_APP_DIR}/VERSION" ]; then
        bbfatal "缺少 ${CAM_APP_DIR}/VERSION（固件版本号，差分升级必需）"
    fi
    install -d ${D}${sysconfdir}
    install -m 0644 "${CAM_APP_DIR}/VERSION" ${D}${sysconfdir}/fw_version

    bbnote "已安装 binary：$(ls -la ${D}${bindir})"
    bbnote "已安装 lib：$(ls ${D}${libdir} | wc -l) 个（含 GStreamer 运行时）"
    bbnote "已安装 plugins：$(ls ${D}${libdir}/gstreamer-1.0 | wc -l) 个"
    bbnote "模型：$(ls -la ${D}${datadir}/cam/npu)"
    bbnote "固件版本：$(cat ${D}${sysconfdir}/fw_version)"
}

# ★★ 依赖追踪：让 Yocto 知道"改了 app/build 下的二进制要重新打包"。
#
#   默认情况下，recipe 不引用这些文件，
#   Yocto **不知道**它们变了 —— 改了 C 代码重新 make 之后
#   直接 bitbake，rootfs 里还是旧二进制。
#   这个坑很难发现：构建"成功"、无任何警告、镜像时间戳还是新的。
#
#   做法：用 do_install 的 file-checksums 把这两个文件登记为输入。
#   一旦它们的内容变了，bitbake 会重新执行 do_install 并重打镜像。
#
#   ⚠️ 为什么不用 `SRC_URI += "file://best.rknn"` 那一套：
#      file:// 要求文件在 FILESPATH（通常是 recipe 目录下）里，
#      而我们的二进制/库/模型在工作区的 app/ 下（模型 4.8MB，
#      拷进 recipe 目录等于在仓库里存两份）。
#      用 FILESEXTRAPATHS 指过去虽然可行，但绝对路径的 FILESPATH
#      在 bitbake 解析期容易出警告/找不到文件。
#      file-checksums 直接接受绝对路径，更直接也更稳。
#
#   ★ VERSION 也登记进来：改了版本号必须重打镜像（否则设备还报旧版本，
#     服务端会按错的 from 版本生成差分包 → 还原 MD5 不符 → 白升级一轮）。
#
#   ★★ 库和模型必须一并登记：它们是**二进制文件**，改了内容但路径没变，
#      bitbake 不会自己发现。漏登记的后果是：换了新模型/新库重新 bitbake，
#      镜像里还是旧的，而且一切看起来都成功。
do_install[file-checksums] += " \
    ${CAM_BIN_DIR}/ota_main:True \
    ${CAM_BIN_DIR}/media_main:True \
    ${CAM_BIN_DIR}/cam_mgr:True \
    ${CAM_RKNN_DIR}/librknnrt.so:True \
    ${CAM_MD_DIR}/libmd_share.so:True \
    ${CAM_MODEL_DIR}/best.rknn:True \
    ${CAM_APP_DIR}/tools/board/start_media_main.sh:True \
    ${CAM_APP_DIR}/VERSION:True \
"

# ★ 本 recipe 的输入是工作区里已编译的二进制，不是 SRC_URI 下载的源码，
#   所以不需要 do_fetch/do_unpack 相关的默认行为。
#   用 EXCLUDE_FROM_SHLIBS 关掉"扫描共享库依赖"（它们是厂商预编译库，
#   没有 SONAME 版本链，也不需要它们提供 provider 信息）。
EXCLUDE_FROM_SHLIBS = "1"

# ★ dev-so：配方装的是**无版本号的预编译 .so**（librknnrt.so / libmd_share.so）。
#   Yocto 默认会把"非符号链接的 .so"判为开发文件，应放 -dev 包，
#   否则报 `non -dev/-dbg/nativesdk package contains symlink .so`。
#
#   为什么不分 -dev：这些不是"开发用库"，而是**运行时必需**——
#   media_main 的 DT_NEEDED 直接就是 librknnrt.so（厂商就是这样命名的，
#   没有 librknnrt.so.2 这种版本链）。拆进 -dev 包的话，镜像里的
#   程序会因找不到库而无法 exec。
#   ⇒ 只关这一项，其它 QA 检查保持开启。
INSANE_SKIP:${PN} += "dev-so"

# ★ already-stripped：两个库是**厂商发布的预编译二进制**，交付时就已经 strip 过。
#
#   Yocto 默认认为"自己构建出来的库应该带符号"，于是对已 strip 的库报：
#       QA Issue: File '/usr/lib/librknnrt.so' ... was already stripped
#   这是**构建流程**的假设，不适用于第三方预编译件。
#
#   ⚠️ 不能靠"把符号塞回去"绕过 —— 我们也没有源码重编。
#      真要调试 NPU 内部只能找厂商要带符号版本。
#   ⇒ 豁免。注意它只影响"能不能单步调试这个库"，不影响运行。
INSANE_SKIP:${PN} += "already-stripped"

# ★★ FILES_SOLIBSDEV = "" —— 阻止 Yocto 把我们的运行时库划进 -dev 包。
#
#   默认规则：`${baselib}/lib*.so`（无版本号）被当作"开发用符号链接"，
#   自动归到 ${PN}-dev。这条规则是为"自己编的库"设计的 ——
#   那种情况下 libfoo.so 是指向 libfoo.so.1.2.3 的软链，运行时不需要它。
#
#   ⚠️ 我们的情况正相反：厂商命名就是 librknnrt.so / libmd_share.so，
#      **没有版本号链**，而 media_main 的 DT_NEEDED 直接就是这个名字。
#      ⇒ 一旦被划进 -dev（镜像默认不装 -dev），运行时就找不到库，
#        表现为 media_main **exec 失败**（不是功能失效）。
#
#   把它设为 "" 等于告诉 Yocto"本配方没有 .so 开发软链"，
#   于是这些文件按下面 FILES:${PN} 的规则进主包。
FILES_SOLIBSDEV = ""

# ★ ldflags：厂商预编译库不一定带 GNU_HASH 段（libmd_share.so 就没有）。
#   该检查的用途是"抓出没用 ${LDFLAGS} 的自己编译产物"——
#   我们没编它们，也无从改，因此豁免。
#   ⚠️ 影响仅限于符号查找略慢（走 sysv hash），不影响正确性。
INSANE_SKIP:${PN} += "ldflags"

FILES:${PN} += " \
    ${bindir}/ota_main \
    ${bindir}/media_main \
    ${bindir}/cam_mgr \
    ${bindir}/gst-inspect-1.0 \
    ${bindir}/gst-launch-1.0 \
    ${libdir}/librknnrt.so \
    ${libdir}/libmd_share.so \
    ${libdir}/*.so* \
    ${libdir}/gstreamer-1.0/*.so \
    ${libexecdir}/gstreamer-1.0/gst-plugin-scanner \
    ${datadir}/cam/npu/best.rknn \
    ${datadir}/cam/start_media_main.sh \
    ${datadir}/cam/wrtc \
"
