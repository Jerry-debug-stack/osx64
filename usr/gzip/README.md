# gzip 用户工具

`gzip INPUT OUTPUT.gz` 压缩一个普通文件；默认压缩级别相当于 `-6`。`gzip -1 INPUT OUTPUT.gz` 优先速度。`gzip -d INPUT.gz OUTPUT` 解压，`gzip -t INPUT.gz` 只校验。输入文件保留，输出文件必须尚不存在；失败时删除不完整输出。

`gzip -cdf [INPUT]` 将单个 gzip member 流式解压到标准输出；不指定输入文件时读标准输入。这是 `tar -xzf` 使用的接口。流式处理不再设 256 MiB 的总大小限制；gzip trailer 的 ISIZE 仍按格式规定的 32 位模值核对。当前不接受拼接的多个 member，也不提供 `tar -czf` 所需的标准输出压缩模式。

压缩和解压核心来自与 `osctl` 相同版本的 miniz，许可证随用户包安装到 `os/licenses/miniz-LICENSE`。
