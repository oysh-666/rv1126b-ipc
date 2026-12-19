# cJSON 1.7.14（vendored）

**上游**：https://github.com/DaveGamble/cJSON
**版本**：1.7.14（`CJSON_VERSION_MAJOR/MINOR/PATCH` = 1/7/14）
**许可证**：MIT（见 `LICENSE`）
**体积**：`cJSON.c` 3195 行 / `cJSON.h` 300 行

## 只放两个文件

```
cJSON.c   cJSON.h   LICENSE
```

**没有** `cJSON_Utils.c/h` —— 那是 JSON Pointer / Patch / Merge Patch 的实现，
本项目用不到（我们只做「解析一个对象、取一个字段、生成一个对象」）。

少一个文件就少一份编译时间和一处分歧风险。

## 为什么 vendoring 而不是 `apt install libcjson-dev`

项目纪律：**用到的东西必须拷进当前项目**。理由在这里尤其成立：

- 目标板是 `aarch64` 交叉编译，宿主机装的 dev 包用不上，还是要 sysroot；
- buildroot 的 sysroot 里没有 cJSON，加它要改 Yocto/buildroot recipe，
  代价远大于拷两个文件；
- cJSON 是**零依赖**的（只用 `string.h` / `stdlib.h` / `math.h` /
  `stdio.h` / `ctype.h` / `limits.h` / `float.h`），
  拷进来不会牵扯出一串传递依赖。

## 为什么选 `irfpa_isp` 那份，而不是 `rkaiq/iq_parser_v2` 那份

`sources/` 下有两份 cJSON，都是 1.7.x，但只有一份能用：

| 来源 | aiq 依赖 | 可用 |
|---|---|---|
| `camera_engine_rkaiq/rkaiq/iq_parser_v2/j2s/` | **有** | ❌ |
| `camera_engine_rkaiq/irfpa_isp/rk_irfpa/third/cJSON/` | 无 | ✅ |

`iq_parser_v2` 那份被 RKAIQ 改过：把 `malloc/free` 换成了 `aiq_mallocz/aiq_free`，
并 `#include "c_base/aiq_base.h"`。那个头只在 RKAIQ 自己的构建树里，
直接拷过来**编译不过**（实测：`致命错误：c_base/aiq_base.h：没有那个文件或目录`）。

⚠️ 这份 `irfpa_isp` 的 `global_hooks.allocate = malloc` 是标准实现，
未做任何修改。

## 编译期注意

上游 `print_number()` 里有一个 `unused-variable`（`test` 变量，
在特定浮点配置下不用）。项目用 `-Werror`，所以在 `app/Makefile` 里
给**这一个目标**加了 `-Wno-unused-variable`：

```makefile
$(BUILD_DIR)/app/third_party/cjson/cJSON.o: $(ROOT)/app/third_party/cjson/cJSON.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Wno-unused-variable $(INCLUDES) -MMD -MP -c $< -o $@
```

**不改第三方源码** —— 改了就无法对照上游，也无法安全升级。

⚠️ 这条规则必须写在 `BUILD_DIR` 定义（`:=` 立即展开）**之后**。
写在前面会让 `$(BUILD_DIR)` 展开成空，目标名变成
`/app/third_party/cjson/cJSON.o`，永不匹配，flags **静默失效**
（编译照跑，只是没带上 `-Wno-*`）。实测踩过一次。

## 为什么不需要额外的 `-I`

`cJSON.c` 里是 `#include "cJSON.h"`（同目录），gcc 默认会搜源文件所在目录。
把它留在自己的目录 ⇒ **全项目的 include 搜索路径里没有 `cJSON.h`**，
不会被误 include 到（也就不会和系统里可能存在的另一份 cJSON 串台）。

## 本项目怎么用它

见 `app/lib/net/wrtc/wrtc_json.c`（计划中）—— 替换掉原来手写的
`json_get_string` / `json_escape`（共 168 行）。

原手写实现的已知不足：

- `\uXXXX` 只做「按 `?` 占位」的最小处理（代码里自己写了这条注释），
  等于静默损坏非 ASCII 内容；
- 只支持「取一个字符串字段」，加 trickle 后要 POST
  `{"sdp":..., "type":..., "candidates":[...]}` 就得再手写一遍数组解析。

## 升级步骤

1. 从上游下载对应版本的 `cJSON.c` / `cJSON.h`（**不要**从 `sources/` 拷，
   那是被改过的旧副本）
2. 校验 `CJSON_VERSION_*` 三个宏
3. 检查 `print_number()` 里那个 unused 变量是否还存在；
   若上游已修，可删掉 Makefile 里的 `-Wno-unused-variable`
4. `sh tools/run_unit_tests.sh json` + `make` 全绿
