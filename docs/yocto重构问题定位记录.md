# Yocto 重构问题定位记录（RV1126B IPC）

> **背景**：把 RV1126B IPC 从"SDK buildroot 方案"迁移到自建 Yocto 工程（`/home/oysh/rv1126b-ipc`）。
> **本文档定位**：只记录 **Yocto 迁移过程中**遇到的问题（区别于 `问题排查记录.md`，那份是 SDK/buildroot 时期的）。
>
> **迁移期问题的共同特征**：绝大多数不是代码 bug，而是
> **「poky 的默认布局/行为」与「Rockchip SDK 的隐含假设」冲突**。
> 例如 poky 的 busybox 装在 `/usr/sbin`，而 Rockchip 的脚本硬编 `/sbin`；
> poky 不把 `/tmp` 做成 tmpfs，而 librkaiq 假设 `/tmp` 可写。
> **这类问题的排查关键是：先找到"被假设成立但实际不成立"的那个前提。**

---

## 0. 通用方法论（从这次迁移中总结，可复用）

### 0.1 先确认"改动是否生效"，再排查"为什么无效"

**这是本次迁移中反复踩的最大坑。** 我多次把"文件内容对了"当成"运行时生效了"，浪费大量时间。

| 改动类型 | ❌ 不可靠的验证 | ✅ 可靠的验证 |
|---|---|---|
| 内核 / DTS | 看 `dtb` 文件内容 | `cat /proc/version`（编译时间戳）+ `cat /proc/device-tree/<node>/status`（**运行时**的设备树） |
| recipe（装了哪些包） | 看 `tmp/work/` 里的文件 | `grep <包名> build/buildhistory/images/*/files-in-image.txt`（`rm_work` 会清 `tmp/work`） |
| recipe（DEPENDS 改动） | 直接 `bitbake` | 必须 `bitbake -c cleansstate <recipe>`，否则 sstate 复用旧结果 |
| 二进制是否上板 | 看本地编出来的 | 板端 `strings /usr/bin/xxx \| grep <新增字符串>` 或 `md5sum` 对比 |

**判断先后的口诀：先证明"新东西在板上"，再研究"它为什么不好使"。**

### 0.2 串口日志是第一手证据源

adb 挂了的时候，串口是**唯一**能看到内核 + 用户态启动全过程的地方。

```bash
picocom -b 1500000 /dev/ttyUSB0 2>&1 | tee /tmp/boot.log
```

**串口 vs adb 的分工**：串口看启动期/崩溃期，adb 看运行期交互。

### 0.3 core dump + gdb + 反汇编：定位"库内部崩溃"的标准手法

当崩溃发生在第三方库（没有源码或不想读源码）时，**从 core dump 反推**比读代码快得多。
完整思路链（详见问题 #3）：

```
复现并拿到 core  →  gdb bt  →  看寄存器找 NULL/异常值  →  readelf 定位 PC 落在哪个库
   →  算偏移 + info symbol 得函数名  →  反汇编函数找可疑调用（如 fopen 后没查返回值）
   →  读 .rodata 里的格式串得到具体路径/参数
```

### 0.4 区分"无害噪音"和"真错误"

只读 squashfs 会产生大量 `Read-only file system` 报错，但**不影响功能**：

```
/etc/rcS.d/S37populate-volatile.sh: line 70: /etc/volatile.cache.build: Read-only file system
rm: can't remove '/var/log': Read-only file system
ln: /tmp/tmp: Read-only file system
```

**判断准则**：这条报错对应的功能是否真的需要？（写缓存/建软链失败，但目标目录已存在 → 无害）

**⚠️ 但有例外**：`ln: /tmp/tmp` 这条看似无害，**实际是问题 #3 的间接线索**（`/tmp` 不可写）。

### 0.5 用数值判断，不用"看起来对"

验证画面时，我最初只确认了"dump 出了 3110400 字节"就以为成功，其实内容是全黑的。
**必须看内容指标**：

```
Y 平面: mean=17.4  min=12  max=255    ← mean<30 基本全黑；正常应 >60
UV 平面: mean=126.4                   ← 接近 128 = 无彩色信息
```

---

## 问题 #1：`/userdata` 未挂载，`adb push` 报只读

- **日期**：2026-09-14
- **涉及文件**：`layers/meta-cam/recipes-core/base-files/files/fstab`、`base-files_%.bbappend`、`layers/meta-cam/recipes-core/meta-cam-init/`
- **状态**：✅ 已解决（板上验证 `df -h /userdata` = 6.2G）

### 1. 现象

```bash
$ adb push capture_test /userdata
adb: error: failed to copy 'capture_test' to '/userdata': remote couldn't create file: Read-only file system
```

```bash
# 板端
ls: /userdata: No such file or directory
/dev/root on / type squashfs (ro,relatime,errors=continue)
```

### 2. 影响

- 日志（`cam_log` 默认写 `/userdata/log`）、录像、OTA 包**全部无处可写**
- 无法往板子推测试程序（`/` 是只读 squashfs）

### 3. 排查过程 / 尝试过的方案

- **尝试 1：怀疑分区丢了** → ❌ 证伪
  ```bash
  $ cat /proc/partitions
  179  41   6547439 mmcblk0p9        ← 分区在，约 6.2GB
  $ ls -l /dev/disk/by-partlabel/
  userdata -> ../../mmcblk0p9         ← udev 已建好设备链接
  ```
  **分区完全正常，只是没人挂它。**

- **尝试 2：查 fstab** → ✅ 找到根因
  ```bash
  $ cat /etc/fstab
  # stock fstab - you probably want to override this with a machine specific one
  /dev/root            /       auto    defaults    1 1
  proc                 /proc   proc    defaults    0 0
  devpts               /dev/pts devpts ...
  tmpfs                /run    tmpfs   ...
  tmpfs                /var/volatile tmpfs ...
  # ← 没有任何 userdata 条目
  ```
  **poky 的 `base-files` 默认 fstab 里就没有 userdata**（而 SDK 的 buildroot 方案有）。
  那行注释 `you probably want to override this with a machine specific one` 就是 poky 在提示"该覆盖它"。

- **尝试 3（我的错误）：把 `mountall` 从 S03 挪到 S08，让它排在 udev 之后** → ❌ **引入更严重的问题**
  - 想法：`PARTLABEL=userdata` 需要 `/dev/disk/by-partlabel/`，而那是 udev 创建的，所以 mountall 必须晚于 udev
  - 实际结果：**udev 整个失效**，见问题 #2
  - 根因：`mountall` 和 `udev` 是**双向依赖**（后详）

### 4. 根因

**三个独立缺陷叠加：**

**① fstab 缺 userdata 条目**
poky `base-files` 的 stock fstab 不含 userdata，而我们没有覆盖它。

**② `/userdata` 挂载点目录不存在**
`mount` 一个不存在的挂载点会失败（`mount point does not exist`）。poky 不建该目录。
→ **即使 fstab 写了也不生效。**

**③ `mountall` 与 `udev` 双向依赖（这是最关键的一条）**

```
mountall(S03) 挂 /run、/var/volatile（tmpfs）
              ↓ 需要
udev(S04) 的 udevd 要建 /run/udev —— 没有 /run 就报
          "could not create /run/udev: Read-only file system" → udev 整个失效

udev(S04) 建 /dev/disk/by-partlabel/*
              ↓ 需要
mountall(S03) 解析 fstab 里的 PARTLABEL=userdata
```

**移动任何一边都会打破另一边。** 我把 mountall 挪到 S08 后，udev 拿不到 `/run` → 直接失效（后果见问题 #2）。

### 5. 修复方案

**核心思路：不靠调顺序解决，改判定方式 —— 让 `mountall` 跳过 userdata，由独立脚本在 udev 之后挂。**

**① `layers/meta-cam/recipes-core/base-files/files/fstab`（覆盖 poky 默认）**

```
/dev/root            /                auto       defaults                            1  1
proc                 /proc            proc       defaults                            0  0
devpts               /dev/pts         devpts     mode=0620,ptmxmode=0666,gid=5       0  0
tmpfs                /run             tmpfs      mode=0755,nodev,nosuid,strictatime  0  0
tmpfs                /var/volatile    tmpfs      defaults                            0  0

# ★ noauto 是绕开顺序矛盾的关键：mountall(S03) 跑在 udev(S04) 之前，
#   那时 /dev/disk/by-partlabel/userdata 还不存在，mount -a 会报错。
#   改由 /etc/init.d/userdata(S09) 在 udev 就绪后自行挂载。
# ★ 用 PARTLABEL 而非 /dev/mmcblk0p9：mmcblk<N> 由探测顺序决定，
#   板上有 SD 卡（mmcblk1），换卡后编号可能变，写死会挂到错误分区。
PARTLABEL=userdata   /userdata        ext4       noauto,noatime                      0  0
```

⚠️ **文件必须以换行结尾** —— busybox `mount` 解析 fstab 时，最后一行若无 `\n` 会被丢弃。

**② `base-files_%.bbappend` 里补上挂载点目录**

```bitbake
do_install:append() {
    install -m 0644 ${WORKDIR}/fstab ${D}${sysconfdir}/fstab

    # 挂载点：poky 的 base-files 不建 /userdata，而 mount 一个不存在的
    # 挂载点会失败（"mount point does not exist"），fstab 写了也不生效。
    install -d -m 0755 ${D}/userdata
    install -d -m 0755 ${D}/userdata/log
}
```

**③ 新增 `meta-cam-init` recipe：`S09userdata` 挂载 + 首次扩容**

```sh
# layers/meta-cam/recipes-core/meta-cam-init/files/userdata（片段）
MNT=/userdata
DEV=/dev/disk/by-partlabel/userdata
STAMP=$MNT/.resized

case "$1" in
    start)
        [ -e "$DEV" ] || { log "$DEV not found (udev not ready?), skip"; exit 0; }
        mountpoint -q "$MNT" || mount -t ext4 -o noatime "$DEV" "$MNT"
        # 首次扩容：parameter.txt 里 userdata 是 :grow，镜像内只有 1MB
        [ -e "$STAMP" ] || { resize2fs "$DEV" && touch "$STAMP"; }
        ;;
esac
```

```bitbake
# meta-cam-init.bb
INITSCRIPT_NAME = "userdata"
INITSCRIPT_PARAMS = "start 09 S . stop 60 0 1 6 ."
```
序号依据：`udev(04) < userdata(09) < read-only-rootfs-hook(29)`

**④ `local.conf` 装机**

```bitbake
CORE_IMAGE_EXTRA_INSTALL += "meta-cam-init"
```

### 6. 验证

```bash
$ df -h /userdata
/dev/disk/by-partlabel/userdata   6.2G   24.0K   6.2G   0%   /userdata

$ mount | grep userdata
/dev/disk/by-partlabel/userdata on /userdata type ext4 (rw,noatime,mb_optimize_scan=0)

$ ls /userdata
lost+found                              ← ext4 正常格式化的标志

$ dmesg | grep resize
EXT4-fs (mmcblk0p9): resizing filesystem from 256 to 1636859 blocks
```

### 7. 经验教训

- **`/proc/partitions` 有分区 ≠ 分区被挂载** —— 两个独立的事
- **`mount` 需要挂载点目录先存在**，否则 fstab 写了也没用
- **遇到顺序矛盾时，先判断是不是"双向依赖"** —— 是的话不能靠调顺序，要拆开（用 `noauto` + 独立脚本）
- **poky 的默认配置是"最小可用"，很多机器相关的设定要自己覆盖**（fstab 就是这么一处）

---

## 问题 #2：刷机后主机完全看不到 USB 设备（adb 连不上）

- **日期**：2026-09-14
- **涉及文件**：`layers/meta-cam/recipes-devtools/android-adbd/android-adbd-prebuilt.bb`
- **状态**：✅ 已解决（`lsusb` 能看到设备，`adb devices` 正常）

### 1. 现象

```bash
$ adb push capture_test /userdata
error: no devices/emulators found

$ lsusb | grep -i rockchip
（空）        ← 主机完全枚举不到 USB 设备，不只是 adb 连不上
```

板端：

```bash
$ cat /sys/kernel/config/usb_gadget/rockchip/UDC
（空）                              ← gadget 没绑定到 UDC

$ cat /sys/class/udc/*/state
not attached                        ← 控制器空闲
```

### 2. 影响

**adb 完全不可用** → 无法推程序、无法看日志，调试能力丧失（只能靠串口）

### 3. 排查过程 / 尝试过的方案

- **尝试 1（我的错误判断）：怀疑 DTS 改动把 ISP 拓扑改坏了，连累启动** → ❌ **证伪**
  - 原因：DTS 改动和 USB 完全无关，我把"时间上相邻"当成了"因果"
  - 用户回退 DTS 后 adb **依然不通** → 证明不是 DTS
  - 教训：**A 发生后 B 发生，不等于 A 导致 B**

- **尝试 2：区分"系统没起来" vs "gadget 没建"** → ✅ 排除前者
  ```bash
  $ ls /sys/class/udc/
  21500000.usb                     ← USB 控制器存在，系统起来了
  $ ps | grep usb-gadget
  367 root  {usb-service} /bin/bash /usr/bin/usb-gadget start     ← 服务在跑
  ```
  **系统正常，是 gadget 没绑上。**

- **尝试 3：读 gadget 自己的日志** → ✅ **找到根因**
  ```bash
  $ cat /var/log/usb-gadget.log
  [2021-01-01 12:54:25] usb-gadget [598]: Starting daemon: /usr/bin/adbd
  /usr/bin/usb-gadget: line 364: /sbin/start-stop-daemon: No such file or directory
  [2021-01-01 12:54:25] usb-gadget [598]: Exited daemon: /usr/bin/adbd
  [2021-01-01 12:54:25] usb-gadget [598]: Starting daemon: /usr/bin/adbd
  /usr/bin/usb-gadget: line 364: /sbin/start-stop-daemon: No such file or directory
  ...（5 秒内重试 20+ 次，死循环）
  ```

### 4. 根因

**`usb-gadget` 脚本硬编 `/sbin/start-stop-daemon`，而 poky 把 busybox applet 装在 `/usr/sbin`。**

```sh
# usb-gadget:352  usb_do_start_daemon()
/sbin/start-stop-daemon -Sqx $DAEMON -- $ARGS      # ← 路径不存在
```

板端实际状态（用户排查得出）：

```
/sbin/start-stop-daemon                  → 不存在
/usr/sbin/start-stop-daemon.dpkg         → 存在（dpkg-start-stop 装的）
busybox --list | grep start-stop
  start-stop-daemon                      → applet 存在，只是没做 /sbin 软链
```

**完整因果链：**

```
/sbin/start-stop-daemon 不存在
  → usb_do_start_daemon() 启动 adbd 失败，while 循环每 0.5s 重试
  → adbd 从未运行 → functionfs 没有读者（缺 "read descriptors" 日志）
  → gadget 无法应答主机的描述符请求
  → 无法绑定 UDC（cat .../UDC 为空）
  → 主机完全看不到 USB 设备
```

**为什么 SDK buildroot 里能用**：SDK 的 busybox 装在 `/sbin`，Rockchip 的脚本就是按那个布局写的。poky 用 `/usr/sbin`。

### 5. 修复方案

**在 recipe 里补软链（不引入 dpkg）**

`layers/meta-cam/recipes-devtools/android-adbd/android-adbd-prebuilt.bb`：

```bitbake
do_install() {
    ...（原有安装项）

    # ★ 补 /sbin/start-stop-daemon：
    #   usb-gadget 脚本硬编该路径（源自 SDK buildroot，那里 busybox 装在 /sbin）。
    #   poky 装在 /usr/sbin，导致该路径不存在 ->
    #     usb-gadget: line 364: /sbin/start-stop-daemon: No such file or directory
    #   -> adbd 起不来 -> functionfs 无读者 -> gadget 绑不上 UDC -> 主机无 USB。
    #   直接软链到 busybox（CONFIG_START_STOP_DAEMON=y 已编入），不引入 dpkg。
    install -d ${D}${base_sbindir}
    ln -sf /bin/busybox ${D}${base_sbindir}/start-stop-daemon
}
```

**同时从 `local.conf` 删掉 `dpkg-start-stop`**：

```bitbake
CORE_IMAGE_EXTRA_INSTALL += "dpkg-start-stop"     # ← 删掉
```

理由：它装到 `/usr/sbin`（位置不对，救不了这个脚本），且把包管理器引入固件是净负担
（几十 KB + 会引入 `/var/lib/dpkg` 目录需求，可能和 `populate-volatile` 冲突）。

### 6. 验证

```bash
$ lsusb | grep -iE "2207|rockchip"
Bus 001 Device 003: ID 2207:0006                       ← ✅ 设备出现

$ adb devices
List of devices attached
c3a0b393042f0547        device                         ← ✅

$ cat /sys/kernel/config/usb_gadget/rockchip/UDC
21500000.usb                                           ← ✅ 已绑定

$ cat /sys/class/udc/*/state
configured                                             ← ✅
```

### 7. 经验教训

- **"主机看不到 USB" 优先查 gadget，不要先怀疑内核/DTS**
  排查顺序：`lsusb`（主机枚举？）→ `ls /sys/class/udc/` → `cat .../UDC` → `cat /var/log/usb-gadget.log`
- **`/var/log/usb-gadget.log` 是 gadget 的第一手日志**，比自己从 dmesg 反推快得多
- **不要因为"时间上相邻"就断定因果** —— 我误判成 DTS 问题，浪费了一轮编译刷机
- **SDK 脚本的硬编路径是迁移期的系统性风险**（这次是 `/sbin`，下次可能是别处）

---

## 问题 #3：`rkaiq_3A_server` 段错误崩溃（画面全黑）

- **日期**：2026-09-14
- **涉及文件**：`layers/meta-cam/recipes-core/base-files/files/fstab`、`sources/kernel/.../rv1126b-alientek-mipi720x1280-ipc.dts`、`sources/camera_engine_rkaiq/rkaiq_3A_server/rkaiq_3A_server.cpp`
- **状态**：🔄 根因已定位并修复（fstab 改好），**待编译刷机验证**

### 1. 现象

**表象**：采集画面全黑。

```bash
$ /userdata/capture_test /dev/video23 1920 1080 30 30 /userdata/f1.nv12
capture: frames=31 timeouts=0 errors=0     ← 采集链路完全正常！
pool:    pushed=31 recycled=31 in_flight=0 ← 零拷贝闭环成立

$ python3 -c "...计算 Y 平面亮度..."
Y 平面: min=12 max=255 mean=17.4           ← ★ 极暗
UV 平面: mean=126.4                        ← 接近 128 = 无色度信息
```

**关键：采集本身没有任何问题，只是"曝光停在最低值"。**

dmesg 给出直接证据：

```
imx415 3-001a: set exposure(shr0) 8 = cur_vts(2250) - val(2242)
imx415 3-001a: set analog gain 0x0
```

**曝光 = 8 行（极短）+ 增益 = 1x** → 画面必然 mean=17。

**深层表象**：本该做 AE 把曝光拉上去的 `rkaiq_3A_server` 崩溃。

```bash
$ /usr/bin/rkaiq_3A_server
...（扫描 media 拓扑）...
DBG: /dev/media3: Get Sensor name: m00_b_imx415 3-001a...
...（无限多个 "Bad media topology"）...
ERR: Bad media topology for: /dev/media15
Segmentation fault                        ← ★ 崩了
```

### 2. 影响

- **画面全黑**，无法用于任何后续环节（编码、推流、录像、算法）
- 根子上是 **3A（AE/AWB）完全没工作**，ISP 用驱动默认参数

### 3. 排查过程 / 尝试过的方案

**这次排查分两个阶段，因为崩溃点变了。**

#### 阶段一：假摄像头（已修复）

- **尝试 1：确认 ISP 和 sensor 是否正常** → ✅ 都正常
  ```bash
  $ dmesg | grep -iE "imx415|rkisp"
  imx415 3-001a: Detected imx415 id 0000e0            ← sensor 探测成功
  csi2-dphy0: dphy0 matches m00_b_imx415 3-001a       ← 已连到 CSI DPHY
  rkisp rkisp-vir0: clear unready subdev num: 0       ← vir0 可用
  rkisp rkisp-vir1: clear unready subdev num: 1       ← vir1 缺 sensor
  ```

- **尝试 2：找可用的采集节点** → ✅ 写探针程序确认（不靠猜）
  ```bash
  # 自己编一个 probe 程序打 QUERYCAP + ENUM_FMT
  $ /userdata/probe /dev/video23
  /dev/video23:
    driver=rkisp_v11 card=rkisp_mainpath bus=platform:rkisp-vir0
    caps=0x84201000 MPLANE STREAMING DEVCAPS           ← 确认是 MPLANE
    fmt[4] NV12 (Y/UV 4:2:0)                           ← 支持 NV12
  ```

- **尝试 3：定位崩溃源** → ✅ 发现是"假摄像头"
  ```bash
  $ /usr/bin/rkaiq_3A_server
  DBG: get rkisp_mainpath devname: /dev/video23         ← vir0，真摄像头
  DBG: /dev/media3: Get Sensor name: m00_b_imx415...
  DBG: get rkisp_mainpath devname: /dev/video31         ← vir1
  DBG: /dev/media4: Get Sensor name: FakeCamera1...     ← ★ 假摄像头！
  ERR: Detect Fack Camera, Please Check Camera Connection
  Segmentation fault
  ```

  读源码找到机制（`rkaiq_3A_server.cpp:333-344`）：

  ```c
  /* Even Camera Bad Connection, setMulCamConc() shall be called if only
   * kernel dts registers multi rkisp_vir node */
  multi++;                                    // ★ 假摄像头也计数
  if (!strncmp(..., "FakeCamera", ...)) {
      ERR("Detect Fack Camera, Please Check Camera Connection\n");
  } else {
      media_infos[i].available = 1;           // 真摄像头才标 available
  }

  if (multi > 1)
      has_mul_cam = 1;                        // 1 真 + 1 假 = 2 → 误判为多摄
  ```

  **这是 Rockchip 的刻意设计**（注释写明"只要 dts 注册了多个 rkisp_vir 节点就要调 setMulCamConc"），
  但后果是：**只有一路真摄像头时 `has_mul_cam=1`，错误地走多摄并发路径 → 空指针崩溃。**

- **尝试 4（我的错误）：禁了 7 个 DTS 节点，想"连整条链路一起禁"** → ❌ **过度设计**
  - 想法：避免留下指向 disabled 节点的悬空引用
  - 实际：**这个理由是错的** —— 日志证明 `rkisp_vir1` 的 media4 本来就能正常 enumerate
  - 用户反问我："必须改这么多吗" → 重新分析后确认 **2 个节点就够**
  - 教训：**"链路通"不等于"链路会出问题"**，不要凭推理扩大改动面

- **最终修复（2 个节点）**：`rv1126b-alientek-mipi720x1280-ipc.dts`

  ```dts
  /*
   * ★ 禁用 CSI1 的 ISP 采集实例（rkisp_vir1）：
   *   硬件上只接了 CSI0 一路 MIPI 摄像头。rkisp_vir1 保持 okay 时，
   *   内核会为它生成 "FakeCamera1" 占位，导致 rkaiq_3A_server：
   *     ① 把它计入 multi++ → has_mul_cam=1 → 错误地走多摄并发路径
   *     ② 解引用空指针 → Segmentation fault
   *
   *   只禁这两个节点即可：每个 rkisp_virN 对应一个 media 设备，
   *   禁掉后 media4 不再出现，也就没有假摄像头。
   *   上游的 csi2_dphy3 / mipi2_csi2 / rkcif_mipi_lvds2 无需处理 ——
   *   它们不含 rkisp 实体，rkaiq 会当作 "Bad media topology" 跳过（无害噪音）。
   */
  &rkisp_vir1        { status = "disabled"; };
  &rkisp_vir1_sditf  { status = "disabled"; };
  ```

  **验证生效**（读**运行时**设备树，不是读 dtb 文件）：
  ```bash
  $ cat /proc/device-tree/rkisp-vir1/status
  disabled                                         ← ✅
  $ for f in /sys/class/video4linux/video*/name; do ...; done | grep mainpath
  video23  rkisp_mainpath                          ← ✅ video31 已消失
  ```

#### 阶段二：`/tmp` 不可写（本次重点，最后定位的问题）

**禁用假摄像头后，`rkaiq_3A_server` 仍然崩溃**，但崩溃点变了：

```bash
$ /usr/bin/rkaiq_3A_server
DBG: /dev/media3: Get Sensor name: m00_b_imx415 3-001a...
Cound not find rkisp dev names, skipped /dev/media4     ← 无 rkisp 实体（正常跳过，之前的假摄像头已消除）
ERR: Bad media topology for: /dev/media4
...（media5~15 同样跳过）...
ERR: Bad media topology for: /dev/media15
Segmentation fault                                       ← ★ 还是崩
```

**注意日志特征：`init_engine()` 和 `engine_thread()` 的任何日志一行都没有**
→ 崩溃发生在**扫描循环之后、engine 线程第一条日志之前**。

##### 定位过程（完整思路链）

**第 1 步：先确认"修复是否真的上板了"**（吸取前两次教训）

```bash
# 对比板子二进制里有没有我新加的错误字符串
$ adb shell 'strings /usr/bin/rkaiq_3A_server | grep "sysctl_init FAILED"'
ERR: rk_aiq_uapi2_sysctl_init FAILED: sensor=%s iq_path=%s
```
→ **新二进制确实上板了**。但**它没打印这行就退出了** → 说明 `sysctl_init` **没返回 NULL**，
我的 NULL 检查没触发，**崩溃在更后面**。这一步避免了我继续在"init 返回 NULL"的错误方向上浪费。

**第 2 步：拿 core dump**

```bash
$ adb shell 'echo "/userdata/core.%e.%p" > /proc/sys/kernel/core_pattern'
$ adb shell 'ulimit -c unlimited; cd /userdata && /usr/bin/rkaiq_3A_server'
Segmentation fault (core dumped)
$ ls -l /userdata/core.rkaiq_3A_server.3425
-rw------- 1 root root 27811840 ... /userdata/core.rkaiq_3A_server.3425

$ adb pull /userdata/core.rkaiq_3A_server.3425 /tmp/
```

**第 3 步：用 gdb 看回溯**

工具用 SDK 自带的 aarch64 gdb（host 的 gdb 不能读 aarch64 core）：

```bash
GDB=/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk/buildroot/output/alientek_rv1126b/host/bin/aarch64-linux-gdb
EXE=<build 目录>/rkaiq_3A_server

$ $GDB -batch -ex "bt" -ex "info registers pc x0 x1" "$EXE" /tmp/core.rkaiq_3A_server.3425

#0  0x0000007f9aa74444 in ?? ()              ← 地址已知，但符号没解出来
#1  0x0000005556ed04d0 in media_infos ()     ← 上层是 rkaiq 的全局数组

pc             0x7f9aa74444
x0             0x0                          ← ★★★ 决定性线索：x0 = NULL
x1             0x7f940009c0
```

**`x0 = 0x0` 是关键** —— 说明是"解引用 NULL 指针"。

**第 4 步：确定崩溃 PC 落在哪个库**（符号没解出来，要先知道是哪个 .so）

```bash
$ readelf -n /tmp/core.rkaiq_3A_server.3425 | awk '/^    0x0000007f9a/{a=$1;b=$2}/^        \//{print a,b,$1}'

0x0000007f9aa00000 0x0000007f9ab8b000 /lib/libc.so.6           ← ★ PC 在这里面
0x0000007f9ab8b000 0x0000007f9ab9d000 /lib/libc.so.6
...
0x0000007f9ac60000 0x0000007f9adee000 /usr/lib/librkaiq.so
```

`0x7f9aa74444` 落在 `libc.so.6` 的 `[0x7f9aa00000, 0x7f9ab8b000)` 内。
**偏移 = `0x7f9aa74444 - 0x7f9aa00000` = `0x74444`**

**第 5 步：解出 libc 里这个偏移是哪个函数**

```bash
$ $GDB -batch -ex "info symbol 0x74444" <sysroot>/lib/libc.so.6
fileno_unlocked + 4 in section .text

$ $GDB -batch -ex "x/6i 0x74444" <sysroot>/lib/libc.so.6
0x74444 <__GI___fileno+4>:   ldr     w1, [x0]        ← ★ 解引用 x0
0x74448 <__GI___fileno+8>:   tbz     w1, #13, 0x74458
...
```

**`__fileno+4` 执行 `ldr w1, [x0]`，而 `x0 = NULL`** → 这就是崩溃点。

**`fileno(NULL)` —— 传了个空的 FILE\* 进去。**

**第 6 步：找出是谁调用的**（看返回地址 x30）

```bash
$ $GDB -batch -ex "info registers x29 x30 sp" "$EXE" /tmp/core...
x30  0x7f9ad21894                ← 返回地址

# 用同样的办法定位它属于哪个库
# 0x7f9ad21894 落在 librkaiq.so 的代码段 [0x7f9ac60000, 0x7f9adee000)
# 偏移 = 0x7f9ad21894 - 0x7f9ac60000 = 0xC1894
```

**第 7 步：解出 librkaiq 里的调用点**

```bash
$ $GDB -batch -ex "info symbol 0xC1894" <librkaiq.so>
rk_aiq_uapi2_sysctl_init + 1908 in section .text

$ $GDB -batch -ex "x/4i 0xC1890" <librkaiq.so>
0xc1890 <rk_aiq_uapi2_sysctl_init+1904>:  bl  0x25ea0 <fileno@plt>
0xc1894 <rk_aiq_uapi2_sysctl_init+1908>:  mov w1, #0x2              ← LOCK_EX
0xc1898 <rk_aiq_uapi2_sysctl_init+1912>:  bl  0x26130 <flock@plt>
0xc189c <...>:                            cbnz w0, 0xc1af4 <...>
```

**这是"打开锁文件 → fileno → flock"的标准模式。**
**`fopen()` 返回了 NULL 却没检查，直接把 NULL 传给 `fileno()`。**

**第 8 步：反汇编找出它要打开什么文件**

```bash
$ $GDB -batch -ex "disassemble rk_aiq_uapi2_sysctl_init" <librkaiq.so> | grep -B4 -A2 "fopen@plt"
0x00000000000c1878 <+1880>:  bl      0x25f00 <__snprintf_chk@plt>   ← 先拼路径
0x00000000000c187c <+1884>:  adrp    x1, 0x177000
0x00000000000c1880 <+1888>:  add     x1, x1, #0x228                 ← 格式串 @ 0x177228
0x00000000000c1884 <+1892>:  mov     x0, x20
0x00000000000c1888 <+1896>:  bl      0x25f70 <fopen@plt>            ← 打开文件
0x00000000000c188c <+1900>:  str     x0, [x19, #208]                ← 存 FILE*（可能是 NULL）
0x00000000000c1890 <+1904>:  bl      0x25ea0 <fileno@plt>           ← ★ 立刻 fileno
```

**读那两个字符串常量：**

```bash
$ $GDB -batch -ex "x/s 0x177228" <librkaiq.so>
0x177228:  "w+"                    ← fopen 的模式（读写、创建、截断）

$ $GDB -batch -ex "x/12s 0x177200" <librkaiq.so>
0x177200: "ing default scene"
0x177218: "/tmp/aiq%d.lock"        ← ★★★ 要找的文件路径！
```

**完整链条终于清晰：**

```c
/* librkaiq 内部，rk_aiq_uapi2_sysctl_init() 里 */
char path[64];
snprintf(path, sizeof(path), "/tmp/aiq%d.lock", idx);
FILE *fp = fopen(path, "w+");      /* ← /tmp 不可写 → 返回 NULL */
/* ❌ 没检查 fp */
fileno(fp);                        /* ← ldr w1, [x0] with x0=NULL → SIGSEGV */
flock(fileno(fp), LOCK_EX);
```

**第 9 步：确认 `/tmp` 为什么不可写**

```bash
$ mount | grep -E " /tmp "
（空）                              ← /tmp 没有独立挂载，落在根文件系统上

$ mount | grep " / "
/dev/root on / type squashfs (ro,relatime,errors:continue)   ← ★ 只读！

$ cat /etc/fstab
tmpfs  /run           tmpfs  ...
tmpfs  /var/volatile  tmpfs  ...
# ← 没有 /tmp 的条目！
```

**根因确定：`/tmp` 是只读 squashfs 上的普通目录，`fopen("w+")` 必然失败。**

**回头串口日志里其实早有伏笔**（被我当成"无害噪音"忽略了）：

```
ln: /tmp/tmp: Read-only file system         ← ★ /tmp 不可写的直接证据
```

### 4. 根因

**两句话：**

1. **`poky` 默认不把 `/tmp` 做成 tmpfs**（只有 `/var/volatile/tmp`），
   而 `/` 是只读 squashfs → **`/tmp` 不可写**。
2. **`librkaiq` 的 `rk_aiq_uapi2_sysctl_init()` 内部会 `fopen("/tmp/aiq%d.lock", "w+")`
   做进程互斥锁，且没有检查 `fopen` 的返回值** → `fileno(NULL)` → SIGSEGV。

**为什么 SDK buildroot 方案没这个问题**：buildroot 的 fstab 里通常有 `tmpfs /tmp`，
且 `/` 是可达写的 ext4。

**两个缺陷叠加才导致崩溃**：poky 的 `/tmp` 布局（环境）+ librkaiq 缺 NULL 检查（代码）。

**另一个附带发现**：`rkaiq_3A_server.cpp` 的 `init_engine()` 同样缺 NULL 检查，
只是这次没触发（`sysctl_init` 返回了非 NULL 的"半初始化"指针）：

```c
/* rkaiq_3A_server.cpp:146-149 原版 */
media_info->aiq_ctx = rk_aiq_uapi2_sysctl_init(...);
rk_aiq_uapi2_sysctl_setListenStrmStatus(media_info->aiq_ctx, false);   // 未检查
```

### 5. 修复方案

**① 主要修复：`fstab` 里把 `/tmp` 挂成 tmpfs**

`layers/meta-cam/recipes-core/base-files/files/fstab`：

```
# ★ /tmp 必须是可写的 tmpfs：
#   librkaiq 的 rk_aiq_uapi2_sysctl_init() 内部会 fopen("/tmp/aiq%d.lock", "w+")
#   并 fileno() 它做 flock。若 /tmp 落在只读 squashfs 上：
#     fopen 返回 NULL -> fileno(NULL) 解引用 0x0 -> SIGSEGV
#   实测 gdb 回溯：
#     #0 __GI___fileno+4 (ldr w1, [x0], x0=0x0)
#     #1 rk_aiq_uapi2_sysctl_init+1908  (bl fileno@plt 之后紧跟 bl flock@plt)
#   字符串证据：0x177218 = "/tmp/aiq%d.lock"
#   poky 默认不把 /tmp 做成 tmpfs（只有 /var/volatile/tmp），故显式声明。
tmpfs                /tmp             tmpfs      mode=1777                       0  0
```

`mode=1777` = sticky bit + 所有人可写（`/tmp` 的标准权限）。

**② 附带加固：给 `init_engine()` 补 NULL 检查**（让失败可读，而不是崩溃）

`sources/camera_engine_rkaiq/rkaiq_3A_server/rkaiq_3A_server.cpp`：

```c
media_info->aiq_ctx = rk_aiq_uapi2_sysctl_init(media_info->sensor_entity_name,
                                              IQ_PATH, NULL, NULL);

/* ★ 补 NULL 检查（Rockchip 原版缺失，导致 SIGSEGV）：
 *   sysctl_init 失败时返回 NULL，原代码立刻把它当有效指针传给
 *   setListenStrmStatus，最终崩在 libc 的 __fileno。*/
if (media_info->aiq_ctx == NULL) {
    ERR("rk_aiq_uapi2_sysctl_init FAILED: sensor=%s iq_path=%s\n",
        media_info->sensor_entity_name, IQ_PATH);
    return;
}

/* 诊断日志：确认实际用的 sensor 名与 iqfile 路径 */
DBG("engine inited: sensor=%s iq_path=%s res=%dx%d\n",
    media_info->sensor_entity_name, IQ_PATH, width, height);
```

**③ 编译**

```bash
cd /home/oysh/rv1126b-ipc/build
source ../sources/poky/oe-init-build-env .
bitbake -c cleansstate base-files      # fstab 是 base-files 装的，必须 cleansstate
bitbake core-image-minimal
cd /home/oysh/rv1126b-ipc && ./scripts/build-update-img.sh
```

### 6. 验证（待执行）

**快速验证（不用刷机，10 秒）：**

```bash
# 串口里手动挂 tmpfs 再跑
mount -t tmpfs -o mode=1777 tmpfs /tmp
/usr/bin/rkaiq_3A_server
# 若不崩 → 根因确认
```

**刷机后完整验证：**

```bash
# ① /tmp 变成 tmpfs
mount | grep " /tmp "
df -h /tmp                             # 期望 tmpfs，约 488M

# ② rkaiq 不再崩
/usr/bin/rkaiq_3A_server
# 期望看到：
#   "engine inited: sensor=m00_b_imx415 iq_path=/etc/iqfiles/ res=2688x1520"
#   "wait stream start event..."（在等采集启动）

# ③ ★ 最终判据：AE 是否真的把曝光拉上去了
/etc/init.d/rkaiq_daemons.sh start; sleep 2
ps | grep rkaiq_3A_server              # 期望有进程

dmesg -c > /dev/null
adb shell '/userdata/capture_test /dev/video23 1920 1080 30 60 /userdata/ae.nv12'
adb shell 'dmesg | grep -iE "exposure|gain"'
```

| 曝光值 | 结论 |
|---|---|
| 从 `exposure 8` 变成几百~几千且在变 | ✅ AE 工作了，画面应该亮 |
| 恒为 `exposure 8` + `gain 0x0` | ❌ AE 仍未生效，需继续查 |

**④ 画面亮度**

```bash
adb pull /userdata/ae.nv12 /tmp/
python3 -c "
d=open('/tmp/ae.nv12','rb').read(); w,h=1920,1080
y=d[:w*h]; print('Y mean=%.1f  (修复前 17.4)' % (sum(y)/len(y)))"
# 期望 > 60
```

### 7. 经验教训

**方法论层面：**

- **core dump + gdb + 反汇编 是定位"库内部崩溃"最有效的手段**
  完整链条：`bt` → 看寄存器找 NULL → `readelf -n` 定位 PC 所属库 → 算偏移 →
  `info symbol` 得函数名 → `disassemble` 找可疑调用 → 读 `.rodata` 拿具体参数。
  **不需要源码就能定位到"哪一行、什么参数"。**
- **寄存器里的 NULL（`x0 = 0x0`）是"解引用空指针"的铁证**，比看 bt 更直接
- **反汇编时注意"调用后没检查返回值"的模式**：
  `bl fopen` 紧跟 `bl fileno` 中间没有 `cbz`/`cbnz` 分支 → 典型缺陷
- **读 `.rodata` 的字符串常量能直接给出"具体是哪个文件/路径"** —— 这一步往往是决定性的

**排查纪律层面：**

- **先确认"修复是否上板"，再分析为什么没效果**
  这次用 `strings <板端二进制> | grep <新增字符串>` 一步排除了"改动没生效"的可能，
  避免在错误方向上继续挖（前两次都在这上面浪费过时间）
- **"无害噪音"要复查**：`ln: /tmp/tmp: Read-only file system` 我最初归为无害，
  实际它是 `/tmp` 不可写的直接证据
- **崩溃点会随修复而移动** —— 修好假摄像头后崩溃点变了，
  说明是**两个独立缺陷**，不能假设"修了 A 就全好了"

**迁移策略层面：**

- **`poky 默认布局` vs `Rockchip 隐含假设` 是迁移期的系统性风险**
  已踩到的：
  | 假设方 | 假设内容 | poky 实际 | 后果 |
  |---|---|---|---|
  | Rockchip usb-gadget | `/sbin/start-stop-daemon` | 在 `/usr/sbin` | adb 完全不可用 |
  | librkaiq | `/tmp` 可写 | `/tmp` 在只读 squashfs | rkaiq 崩溃 |
  | SDK fstab | 有 `/userdata` 条目 | poky 没有 | userdata 挂不上 |
  | SDK | `/dev/block/by-name/*` | poky 用 `/dev/disk/by-partlabel/*` | 路径找不到 |
  | busybox | `head -N` 可用 | busybox 不支持 | 脚本报错 |

  **预判方向**：凡是 SDK 脚本/库"硬编路径"或"假设某个目录可写"的地方，
  迁移时都要主动核对。

---

## 附：本次排查用到的工具/技巧清单

| 场景 | 工具/命令 |
|---|---|
| 确认改动是否上板 | `strings <板端二进制> \| grep <新字符串>`、`md5sum` 对比 |
| 确认内核是否更新 | `cat /proc/version`（看编译时间戳） |
| 读**运行时**设备树 | `cat /proc/device-tree/<node>/status` |
| 确认包装进镜像 | `grep <包> build/buildhistory/images/*/files-in-image.txt` |
| 拿 core dump | `echo "/userdata/core.%e.%p" > /proc/sys/kernel/core_pattern` + `ulimit -c unlimited` |
| 分析 aarch64 core | SDK 的 `aarch64-linux-gdb`（host gdb 读不了） |
| 定位 PC 所属库 | `readelf -n core \| awk ...` 看 NT_FILE 映射 |
| 解符号 / 反汇编 | `gdb -ex "info symbol <off>" -ex "disassemble <func>" <so>` |
| 读字符串常量 | `gdb -ex "x/s <addr>" <so>`、`strings <so> \| grep <关键词>` |
| 确认 /tmp、/run 挂载 | `mount \| grep -E " /tmp "` |
| 查启动顺序 | `ls /etc/rcS.d/`（`S<num><name>` 数字小者先跑） |
| 看 gadget 状态 | `ls /sys/class/udc/`、`cat /sys/kernel/config/usb_gadget/rockchip/UDC` |
| gadget 第一手日志 | `cat /var/log/usb-gadget.log` |
| 判断画面亮度 | `python3 -c "...算 Y 平面 mean..."`（mean>60 正常） |
| 看 AE 是否工作 | `dmesg \| grep -iE "exposure\|gain"`（值在变 = AE 工作） |
