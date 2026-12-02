# UTF-8 路径与终端

用户路径、符号链接目标和目录项使用 UTF-8。VFS 拒绝过长或非法编码；
`NAME_MAX` 为 255 **字节**，`PATH_MAX` 为 4096 字节，包含末尾 NUL。
ext2 和 RAMFS 仍按原始字节区分大小写，不做 Unicode 规范化或折叠。
磁盘中已有的非法目录项使 `getdents` 返回 `EILSEQ`，不会静默跳过。
部署严格校验的内核前，用 `tests/build_unicode_preflight.sh` 构建扫描工具，
在旧内核上只读扫描 `/persist` 和 `/boot`；步骤见 `tests/README.md`。

newlib 启用多字节支持，程序启动时 `LC_CTYPE` 默认为 `C-UTF-8`。
程序仍可调用 `setlocale` 选择其他 locale。文件内容仍是字节流；
此约定只约束名称和终端文本。

图形终端保留内建 ASCII 字模用于早期启动。`font` 包保存固定版本的
[GNU Unifont 18.0.02](https://unifoundry.com/unifont/index.html)
Plane 0 `.hex.gz`，构建时由 `gen_font` 转成索引加变长 8×16／16×16
位图，安装在 `/run/os/share/fonts/unifont-bmp.bin`。系统选定 `/run/os`
后、启动 PTY 前验证并加载整个文件；文件缺失或格式错误时使用 ASCII
字模并以占位符显示其他字符。补充平面仍接受合法 UTF-8，缺字形时占位。
Unifont 的 OFL 1.1 授权随字体包安装。

终端列宽依据 [Unicode 18.0](https://www.unicode.org/versions/Unicode18.0.0/)
的 EastAsianWidth 与 DerivedGeneralCategory 数据生成；东亚宽／全宽为
两格，组合及格式字符通常为零格，其余为一格。未实现复杂文字塑形、
字素簇编辑或本机中文输入法。串口与 SSH 客户端自行渲染 UTF-8；
本地图形终端使用上述字模。
