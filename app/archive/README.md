# archive/ —— 已归档的代码

本目录下的内容**不参与构建**（`app/Makefile` 的 `SRCS`/`OTA_SRCS`/`MGR_SRCS`
都不包含它），也不在 `compile_commands.json` 里。

## 为什么保留而不是删除

| 理由 | 说明 |
|---|---|
| 能力凭证 | `handwritten-webrtc/` 是一套从零手写的 WebRTC 协议栈（无第三方 WebRTC 库），约 22500 行、19 个单测套件在归档时全绿 |
| 可恢复 | 未来若 GStreamer 路线受限于目标板（版本、体积、可控性），这套代码是退路 |
| 决策留痕 | 归档 README 记录了「为什么从自研切到 webrtcbin」，避免以后重复论证 |

## 为什么会让搜索变噪

这些文件不在编译列表里，但 IDE 索引、全局搜索、`grep -r` 仍会命中。
本地已在 `.vscode/settings.json` 的 `search.exclude` / `files.watcherExclude`
里排除，所以**搜索/跳转不会打扰**，但文件仍可在资源管理器里浏览。

> ⚠️ 本仓库的 `.gitignore` 忽略了 `.vscode/`（视为个人配置），
> 所以新克隆的工作区不会自动带上这条设置。需要的话自己加：
>
> ```json
> { "search.exclude": { "**/app/archive": true } }
> ```
>
> 命令行排查时用 `grep -r --exclude-dir=archive ...` 即可。

> 如果你希望彻底不在资源管理器显示，把 `files.exclude` 也加上
> `app/archive/**` 即可 —— 这是个人偏好，默认不这么做，避免"代码消失了"的错觉。

## 内容

```
archive/
└── handwritten-webrtc/       手写 WebRTC 自研栈（关卡 1~10）
    ├── README.md             归档说明、为什么换路线、如何取回
    ├── lib/net/{stun,dtls,dtls_srtp,sdp,rtcp,bwe,session,server,http,srtp}
    └── tools/net/...         当时的探针与端到端测试（含证书/静态页历史副本）
```

> ⚠️ 历史副本只是留档：证书与静态页的**现役**位置是
> `app/tools/net/wrtc/certs/` 与 `app/tools/net/wrtc/static/`
> （`tools/deploy_assets.sh` 已改为使用这两个目录）。
> 归档里那份 `static/index.html` 是 865 行的旧页面，不要拿去部署。

## 取回（重新启用）

1. 把 `archive/handwritten-webrtc/lib/net/**` 移回 `app/lib/net/`
   （注意与现役 `lib/net/rtp`、`lib/net/rtsp`、`lib/net/wrtc` 不重名）
2. 在 `app/Makefile` 的 `SRCS` 里加入对应目录的 wildcard，
   `LDLIBS` 补 `-lsrtp2 -lssl -lcrypto`
3. 单测：把 `archive/handwritten-webrtc/tools/**` 下的测试按
   `tests/unit/` 的约定注册到 `tools/run_unit_tests.sh`
4. `make check-layout` + `sh tools/run_unit_tests.sh` 验证

详细步骤见 `handwritten-webrtc/README.md` 的「如何取回」一节。

## 清理策略

- **不要**在这里放"暂时用不到但以后可能用"的散文件 —— 归档目录一旦变成
  杂物堆，就再也说不清哪些是资产、哪些是垃圾。
- 判定标准：**能编译或能演示**的东西才进 archive；不能的应当直接删。
