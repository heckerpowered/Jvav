#!/bin/zsh
set -euo pipefail
cd "${0:A:h}"

compiler=${MAMBA:-../../build/managed/project}
if [[ -z ${MAMBA:-} && ! -x $compiler ]]; then
    compiler="$HOME/.vscode/extensions/jvav.jvav-0.1.44/dist/mamba"
fi
if [[ ! -x $compiler ]]; then
    echo '请用 MAMBA=/path/to/mamba ./build.command 指定支持 target.choose 的编译器。' >&2
    exit 1
fi

mkdir -p build
"$compiler" --emit-machine aarch64 --entry checkout order.jvav -o build/plain.bin
"$compiler" --emit-machine carnival --entry checkout order.jvav carnival.jvav -o build/order.bin

cd build
xcrun clang -arch arm64 -DPLAIN -c ../frame.S -o plain.o
xcrun clang -arch arm64 -c ../frame.S -o order.o
xcrun clang -arch arm64 ../cashier.c order.o -o cashier
printf '\n  checkout · 仅统计 Jvav 函数体\n'
for name in plain order; do
    xcrun otool -tvV "$name.o" | sed '1,/^_checkout:/d' > "$name.asm"
    # 第一份输入按助记符统计，第二份按原始字节统计。-v 保留重复行。
    od -An -v -t u1 "$name.bin" | awk -v name="$name" '
        function entropy(hist, total, key, p, h) {
            for (key in hist) {
                p = hist[key] / total
                h -= p * log(p) / log(2)
            }
            return h
        }
        FILENAME != "-" { if (++ops[$2] == 1) types++; n++; next }
        { for (i = 1; i <= NF; i++) { bytes[$i]++; size++ } }
        END {
            printf "  %-9s %3d 条  %2d 种  %.3f bit/指令  %.3f bit/字节\n",
                (name == "plain" ? "aarch64" : "carnival"), n, types,
                entropy(ops, n), entropy(bytes, size)
        }
    ' "$name.asm" -
done
printf '\n'
./cashier
printf '\n两份反汇编已写入 %s\n' "$PWD"
