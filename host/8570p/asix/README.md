# 宿主机 ASIX USB 网卡

开发机使用的 USB 网卡在本次记录中由 ASIX 官方 `ax_usb_nic` 模块驱动。
源码来自 [ASIXElectronics/asix-usb-nic-linux-driver](https://github.com/ASIXElectronics/asix-usb-nic-linux-driver)
提交 `42feb1252fe0669845a8d6714bcc77bfc19eea1d`。
[本地补丁](asix-42feb125-strscpy.patch)将两处 `strncpy` 改为
`strscpy`，以适配当时宿主机内核；它与原开发目录中的未提交改动一致。
补丁触及的上游文件标有 `GPL-2.0`。

需要重新构建时，在 Linux 宿主机安装与**当前运行内核匹配**的构建头文件，
然后从 osx64 仓库根目录执行：

```sh
git clone https://github.com/ASIXElectronics/asix-usb-nic-linux-driver \
    target/asix-driver-src
git -C target/asix-driver-src checkout --detach \
    42feb1252fe0669845a8d6714bcc77bfc19eea1d
git -C target/asix-driver-src apply \
    "$PWD/host/8570p/asix/asix-42feb125-strscpy.patch"
make -C target/asix-driver-src -j"$(nproc)"
```

产物 `target/asix-driver-src/ax_usb_nic.ko` 与宿主机内核绑定，不提交到
osx64 仓库。加载后可运行 `host/8570p/link.sh ensure` 绑定开发网卡。
曾使用的 USB 网卡 MAC 为 `6c:1f:f7:d1:b1:fb`；宿主内核自带的
`cdc_ncm` 也可作为另一种驱动，但当时的 PXE 测试最终采用 ASIX 模块。
