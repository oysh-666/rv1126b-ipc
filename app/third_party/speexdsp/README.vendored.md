# SpeexDSP 1.2.1（vendored）

本目录是上游 SpeexDSP 1.2.1 的**原样源码**，用于音频降噪（NS）与回声消除（AEC），
由 `media_main` 以**静态库**方式链接。

## 来源与校验

| 项目 | 值 |
|---|---|
| 上游 | https://gitlab.xiph.org/xiph/speexdsp |
| 版本 | 1.2.1 |
| 源码包 | `speexdsp-1.2.1.tar.gz` |
| SHA-256 | `8c777343e4a6399569c72abc38a95b24db56882c83dbdb6c6424a5f4aeb54d3d` |

该 SHA-256 与 Yocto poky 中 `speexdsp_1.2.1.bb` 登记的完全一致
（校验时间 2026-10-18），因此本目录内容等价于构建系统使用的那一份。

> 源码包本身没有进仓库（900KB 压缩包 + 已解压源码属重复）。
> 需要重新校验时，从上游拉同名 tarball 后比对上面的 SHA-256。

## 构建

```sh
sh app/tools/build_speexdsp.sh          # aarch64（交叉，固件用）
sh app/tools/build_speexdsp.sh --clean  # 清干净重编
sh app/tools/build_speexdsp.sh --host   # 宿主 x86_64（仅调试，不用于固件）
```

产物落在 `app/third_party/speexdsp-build/`（`.gitignore` 忽略）：

```
speexdsp-build/libspeexdsp/.libs/libspeexdsp.a
```

**只保留静态库**，原因：

- 固件里不必额外放 `.so`，少一个"镜像里有没有这个库"的前置条件
- 目标板上不需要为它设置 `LD_LIBRARY_PATH`
- 无 PLT 间接跳转，实时路径少一层开销

配置项与 `config.h` 由脚本重建，固定为 `--enable-static --disable-shared
--disable-examples --disable-neon`：

- `--disable-neon` 是**实测结论**，不是保守选择 —— 1.2.1 的 NEON 汇编路径
  在 aarch64 下会落到 `fixed_arm4.h` 的 32 位寄存器约束，编译不过；
  纯 C 路径在降噪/AEC 这种低频任务上性能足够。
- `FIXED_POINT` 未开启（用浮点），与 `--host` 默认一致。

## 升级流程

1. 解压新版本到本目录（覆盖前先 `git rm -r` 旧内容，避免残留已删文件）
2. 更新本文件的版本号与 SHA-256
3. `sh app/tools/build_speexdsp.sh --clean`
4. `cd app && make` + `sh tools/run_unit_tests.sh`
5. 上板验证：`lib/media/audio/ns.c` 与 `aec.c` 的行为（见
   `docs/问题排查记录.md` 里降噪相关的条目）

## 许可

SpeexDSP 使用 BSD-3-Clause，见 `COPYING`。
