# OP-TEE 测试用户态与最小 TA

本目录用于验证 RV1126B 上的 OP-TEE 用户态链路：

- `tee-supplicant`、`libteec.so.1`：来自 ALIENTEK SDK
  `external/security/bin/optee_v2/lib/arm64/`，AArch64 预编译件；
- `ta/hello`、`ca/hello`：项目自带的最小测试 TA/CA（TA 使用 SDK 的
  `rk_trng_api`，源文件已随仓库保存）；
- `init/tee-supplicant`：SysV 启动脚本；
- `prebuilt/`：Yocto `optee-test` recipe 直接安装的文件。

测试 TA 的 UUID 为 `e8f3a1c2-4b5d-4f6e-9a7b-1c2d3e4f5a6b`。**该 TA 必须编译为
32 位 ARM（OP-TEE 安全世界是 32 位；SDK 预编译 TA 也是 ELF32）**，而 CA 仍是
64 位 AArch64。它只做一件事：
调用 Rockchip `rk_get_trng()`（内部通过 RK OS service PTA）生成 16 字节
随机数。当前 RV1126B 的 OP-TEE 3.13 上直接调用 `TEE_GenerateRandom()` 会使
TA panic（`TEEC_ERROR_TARGET_DEAD`），所以测试 TA 改用 RK 硬件 TRNG API；
同时把 TA 栈扩大到 8 KiB。CA 打开该 TA 并打印结果，用于证明
“用户态 libteec -> tee-supplicant -> OP-TEE -> TA”整条链路可用。

这不是生产用的设备密钥 TA；生产方案需要替换为只暴露最小密钥操作接口的
自定义 TA。`keybox` 示例也不能直接作为生产 OTA 私钥方案。

## 构建

```sh
# TA 签名脚本需要 pycryptodome：
#   python3 -m pip install --target /tmp/optee-pydeps pycryptodome
#   export PYTHONPATH=/tmp/optee-pydeps
./optee/build-test.sh
```

脚本默认使用
`/home/oysh/linux6.1_sdk_rv1126b/atk_dlrv1126b_linux6.1_sdk`，
可通过 `SDK_DIR` 覆盖。TA 使用 SDK 的 `export-ta_arm32`、ARM32 工具链
和测试 OEM 签名密钥，所以 `prebuilt/*.ta` 只能用于调试/验证。TA 内随仓库带了
`rk_trng_api.c` 及 `rk_os_service.h`（BSD-2-Clause，来自 SDK）以获取硬件随机数。

## 设备验证

recipe 会把以下文件装进镜像：

- `/usr/sbin/tee-supplicant`
- `/usr/lib/libteec.so.1.0.0` 及 `libteec.so.1`
- `/lib/optee_armtz/e8f3a1c2-4b5d-4f6e-9a7b-1c2d3e4f5a6b.ta`
- `/usr/bin/hello_ca`
- `/etc/init.d/tee-supplicant`
- `/data -> /userdata`（供 OP-TEE REE FS 安全存储使用 `/data/tee`）

启动后直接运行：

```sh
/usr/bin/hello_ca
```

预期输出一行 16 字节十六进制随机数。

## 注意

- 根文件系统是只读 squashfs，TA 必须由固件安装到 `/lib/optee_armtz`，
  不能运行时直接写进 rootfs。
- 完整 `update.img` 会清空 `/userdata`；重新刷整包后需要重新注入
  `/userdata/ota/device_private.pem`。
- 本测试不写 OTP/eFuse，也不启用版本防回滚。
