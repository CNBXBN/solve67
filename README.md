# 67计算软件

保持数字顺序，用四则运算、括号和相邻数字拼接凑出 **67**。输入上限为 **1145141919810**。

例如，输入 `3587909523`，只用 4 个运算符就能得到 **3 + 587 + 9 − 09 − 523 = 67**。这里的 `09` 按十进制读作 9。

![67计算软件的计算结果](docs/result.png)

## 下载 v1.1

| 平台 | 下载 | 运行方式 |
| --- | --- | --- |
| Windows 10 / 11 x64 | [64 位程序](https://github.com/CNBXBN/solve67/releases/download/v1.1/solve67-v1.1-windows-x64.exe) | 双击运行 |
| Windows 10 x86 | [32 位程序](https://github.com/CNBXBN/solve67/releases/download/v1.1/solve67-v1.1-windows-x86.exe) | 双击运行 |
| Linux x86_64 / ARM64 | [Linux 压缩包](https://github.com/CNBXBN/solve67/releases/download/v1.1/solve67-v1.1-linux.tar.gz) | 解压，运行 `./start.sh` |

[完整包与 SHA-256 校验清单](https://github.com/CNBXBN/solve67/releases/tag/v1.1) · [其它解法预览](docs/solutions.png)

程序已内置界面和原创循环音乐。界面通过本机浏览器打开，服务仅监听 `127.0.0.1`，无需联网计算。建议使用新版 Edge、Chrome、Chromium 或 Firefox。若音乐未自动播放，请点击界面右上角的「开启音乐」。

Linux 预编译程序面向 glibc 2.17 及以上版本。图形界面需要桌面环境和中文字体。解压后也可以在终端中使用命令行模式。

```sh
tar -xzf solve67-v1.1-linux.tar.gz
cd solve67-linux
./start.sh
```

## 如何计算

1. 输入 1 至 13 位非负整数，保留前导零。每一位都用一次，顺序不变。
2. 选择 CPU 多线程或检测到的 OpenCL 显卡，点击「开始计算」或按 Enter。
3. 先显示符号最少的解法和首解用时。其余解法收集完成后，可查看总用时。
4. 点击「查看其它解法」，按符号数筛选、翻页、复制或导出 TXT。默认最多收集 5,000 条，点击「搜索更多」可提高至 25,000 条。

只允许二元加减乘除和括号，不能除以零。每个运算符计 1 个符号，每对括号计 2 个，数字拼接不计。按符号数递增搜索，使用精确分数复核结果。为控制内存和耗时，相同值的子表达式只保留部分代表写法，找到首解后继续搜索的时间也有限制。界面显示已收集条数。

CPU 最多使用 16 个线程。GPU 模式由所选显卡并行检测无括号候选式，由 CPU 处理带括号搜索和结果验证。显卡需要可用的 OpenCL 驱动，Linux 还需要 OpenCL ICD 加载器。缺少可用显卡或初始化失败时使用 CPU。首次 GPU 调用会编译内核，短输入可能使用 CPU 更快。

## 从源码构建

依赖 Python 3 和支持 C++17 及多线程的 GCC。OpenCL 在运行时动态加载。界面、图标和音频资源位于 `src/`。

**Windows** 使用 MinGW-w64 的 g++ 和 windres，在项目根目录执行以下命令。

```bat
src\build-windows.cmd
src\solve67.exe
```

**Linux** 在项目根目录执行以下命令。

```sh
sh src/build-linux.sh
./src/solve67
```

## 命令行与测试

```sh
./src/solve67 --devices
./src/solve67 --solve 3587909523
./src/solve67 --solve 1145141919810 0
python3 src/verify.py ./src/solve67
```

`--solve` 的可选设备参数从 0 开始，省略或指定 -1 使用 CPU。输出 JSON，时间单位为毫秒。给验证脚本追加设备编号可同时测试 GPU。脚本检查数字顺序、精确分数值、去重、排序和非法输入，并用独立的区间算法复核短样本的最少符号数。

已在 Windows 10 x64 上测试 64 位与 32 位程序、RTX 4060 Ti 显卡和 CPU，在 WSL 的 Ubuntu 24.04 x86_64 上测试 Linux CPU 版本。尚未在 Windows 11、Linux ARM64 实机和 Linux 显卡上验证。

## 许可

项目代码沿用 [MIT 许可](LICENSE.md)。
