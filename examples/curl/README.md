# A curl-style client in Jvav

This command-line project was created with `lakers new curl`. It uses the Jvav standard library for requests, TLS and file I/O. It runs independently of system curl, libcurl and OpenSSL. In `main()`, `try arguments()` reads the command line without exposing native pointers.

## Build

Start in the repository root. Use a Mamba compiler with `std.network` and `std.system.command_line`. Skip the `export` if your installed KDJ already includes both modules.

```sh
cd examples/curl
export JVAV_COMPILER="$PWD/../../build/project"
lakers build --release
lakers run --release -- --help
```

`lakers build --release` prints the executable path. In the examples below, everything after the standalone `--` goes to the program. Run the binary directly to omit Lakers startup messages.

## Common commands

```sh
lakers run --release -- -I google.com
lakers run --release -- -sSL -o page.html https://google.com/
lakers run --release -- -fsS -o /dev/null -w '%{http_code} %{size_download}\n' https://google.com/
```

The default scheme is HTTPS. Specify `http://` for plain HTTP. When comparing the client with system `curl --http1.1`, pass the same complete URL to both.

For a local service, point `--cacert` at a separate trusted CA file for the issuer of the server certificate. These examples assume port 9443.

```sh
lakers run --release -- --cacert root.pem -G -d 'page=1' -d 'limit=10' https://localhost:9443/items
lakers run --release -- --cacert root.pem -H 'X-Test: yes' --json '{"text":"你好"}' https://localhost:9443/items
lakers run --release -- --cacert root.pem -X PATCH --data-binary @changes.bin https://localhost:9443/item
lakers run --release -- --cacert root.pem -T upload.bin https://localhost:9443/file
```

- `-d` sends form data by default. Repeated values are joined with `&`. A leading `@` reads a file, strips CR, LF and NUL, then decodes UTF-8. Use `--data-raw` for a literal `@` or `--data-binary @file` to preserve the original bytes.
- `-i` includes response headers. `-I` sends HEAD. By default, the body goes to standard output unchanged and diagnostics go to standard error. For status 400 or higher, `-f` suppresses the body and exits with 22.
- `-L` follows up to 50 redirects and outputs the final body. With `-iL` or `-IL`, the output also includes each intermediate status line and headers. The client rejects HTTPS downgrades to HTTP. Across origins it drops custom headers and does not resend the body. Supported redirect references include absolute paths, filenames in the same directory and query strings.
- `-o` and `-O` use `file.create`. An existing file stays untouched and the program exits with 23. Use `-o -` for standard output or `-o /dev/null` to discard the response.
- `-w` accepts `%{http_code}`, `%{response_code}`, `%{size_download}`, `%{url_effective}`, `%%`, `\n` and `\t`.
- TLS 1.3 defaults to X25519MLKEM768 and AES-128-GCM. HTTPS always verifies the server certificate. `--require-ml-dsa` also requires ML-DSA signatures and rejects plain HTTP.

## Scope and recorded comparisons

The client handles one HTTP or HTTPS URL per invocation. It sends HTTP/1.1 requests and buffers the entire body up to 8 MiB. Proxies, progress bars, HTTP/2, HTTP/3, connection timeouts and other protocols are outside this example's scope.

| Case | Recorded result |
| --- | --- |
| Binary download from the same local HTTPS service | All 23,044 bytes matched system curl. |
| Local 404 with `-fsS` | Both clients left standard output empty and exited with 22. |
| `-i` and `-I` | The client writes `response.status_line` directly. The status line, headers and body matched system curl byte for byte on a local service with fixed content. |
| `https://google.com/` | One run returned `HTTP/1.1 301 Moved Permanently`, then 200 at `https://www.google.com/`. Public responses can vary by time and region. |
| Arguments | `std.system.command_line` returned an independent `vector<string>` preserving Chinese text, empty arguments and embedded spaces. |

## Source guide

Start with `transfer` in [main.jvav](src/main.jvav). [options.jvav](src/options.jvav) parses arguments and option combinations. [request.jvav](src/request.jvav) handles requests, file input and redirect URLs. [output.jvav](src/output.jvav) handles binary output, file closure and statistics.
