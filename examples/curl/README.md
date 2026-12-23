# 用 Jvav 写一个 curl

这是用 KDJ 的 `lakers new curl` 创建的命令行项目。请求、TLS 和文件读写都走 Jvav 标准库。程序不调用系统 curl、libcurl 或 OpenSSL。在 `main()` 中调用 `try arguments()` 就能取得命令行参数，无需处理原生指针。

## 构建

在仓库根目录执行以下命令。需要支持 `std.net` 和 `std.system.command_line` 的 Mamba。如果安装的 KDJ 已包含这两个模块，可以省略 `export`。

```sh
cd examples/curl
export JVAV_COMPILER="$PWD/../../build/project"
lakers build --release
lakers run --release -- --help
```

`lakers build --release` 输出可执行文件的路径。下面用 `lakers run --release --` 运行项目，单独的 `--` 后面都是程序参数。直接运行生成的二进制可以省去 Lakers 的启动信息。

## 常用命令

```sh
lakers run --release -- -I google.com
lakers run --release -- -sSL -o page.html https://google.com/
lakers run --release -- -fsS -o /dev/null -w '%{http_code} %{size_download}\n' https://google.com/
```

省略协议时默认使用 HTTPS。需要明文 HTTP 时，请写完整的 `http://` 地址。对照系统 `curl --http1.1` 时，给两者传入同一个完整 URL。

用本机测试服务时，让 `--cacert` 指向签发服务端证书的独立可信 CA 文件。以下命令假设服务监听 9443 端口。

```sh
lakers run --release -- --cacert root.pem -G -d 'page=1' -d 'limit=10' https://localhost:9443/items
lakers run --release -- --cacert root.pem -H 'X-Test: yes' --json '{"text":"你好"}' https://localhost:9443/items
lakers run --release -- --cacert root.pem -X PATCH --data-binary @changes.bin https://localhost:9443/item
lakers run --release -- --cacert root.pem -T upload.bin https://localhost:9443/file
```

- `-d` 默认发送表单，多次指定用 `&` 连接。以 `@` 开头时读文件，去掉 CR、LF 和 NUL，按 UTF-8 解码。用 `--data-raw` 发送字面的 `@`，用 `--data-binary @文件` 保留原始字节。
- `-i` 包含响应头，`-I` 发送 HEAD。默认把正文原样写到标准输出。诊断写到标准错误。`-f` 遇到 400 及以上状态时返回 22 并抑制正文。
- `-L` 最多跟随 50 次跳转。默认输出最终响应正文，`-iL` 和 `-IL` 还保留沿途各次响应的状态行和头字段。拒绝从 HTTPS 跳转到明文 HTTP。跨源跳转不转发自定义请求头，也不重发请求体。相对路径支持常见的绝对路径、同目录文件名和查询串。
- `-o` 和 `-O` 通过 `file.create` 创建新文件。已有文件保持不变，返回 23。`-o -` 写标准输出，`-o /dev/null` 丢弃响应。
- `-w` 支持 `%{http_code}`、`%{response_code}`、`%{size_download}`、`%{url_effective}`、`%%`、`\n` 和 `\t`。
- `--require-ml-dsa` 额外要求 ML-DSA 签名。默认 TLS 1.3 使用 X25519MLKEM768 和 AES-128-GCM。HTTPS 始终验证服务端证书，`--require-ml-dsa` 会拒绝明文 HTTP。

## 范围和对照结果

这是单 URL 的 HTTP 和 HTTPS 示例。程序按 HTTP/1.1 发送请求，完整缓存最多 8 MiB 的正文。没有代理、进度条、HTTP/2、HTTP/3、连接超时或其他传输协议。

| 场景 | 实际观察 |
| --- | --- |
| 本机同一 HTTPS 服务下载二进制 | 和系统 curl 的 23,044 个字节完全相同 |
| 本机 404 和 `-fsS` | 两者标准输出为空，退出码都是 22 |
| `-i` 和 `-I` | 直接输出 `response.status_line`，本机固定内容服务的状态行、响应头和正文与系统 curl 逐字节一致 |
| `https://google.com/` | 复测收到 `HTTP/1.1 301 Moved Permanently`，跟随到 `https://www.google.com/` 后收到 200。公网内容可能随时间和地区变化 |
| 命令行 | `std.system.command_line` 返回独立的 `vector<string>`，保留中文、空参数和参数中的空格 |

## 阅读代码

从 [main.jvav](src/main.jvav) 的 `transfer` 开始。[options.jvav](src/options.jvav) 负责参数和选项组合，[request.jvav](src/request.jvav) 负责请求、文件输入和跳转地址，[output.jvav](src/output.jvav) 负责二进制输出、文件关闭和统计格式。
