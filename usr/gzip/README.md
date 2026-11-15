# gzip 用户工具

`gzip INPUT OUTPUT.gz` 压缩一个普通文件；默认压缩级别相当于 `-6`。`gzip -1 INPUT OUTPUT.gz` 优先速度。`gzip -d INPUT.gz OUTPUT` 解压，`gzip -t INPUT.gz` 只校验。输入文件保留，输出文件必须尚不存在；失败时删除不完整输出。

当前只处理单个 gzip/DEFLATE member，不接受拼接的多个 member、标准输入输出或目录。输入或解压结果最多 256 MiB。它压缩已有的 tar 文件，但不负责创建 tar：系统用户包的 ustar 仍由构建过程生成，安装时可直接把 `.tar.gz` 交给 `osctl install-archive`。

压缩和解压核心来自与 `osctl` 相同版本的 miniz，许可证随用户包安装到 `os/licenses/miniz-LICENSE`。
