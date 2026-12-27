# The Mandelbrot set in Jvav

[mandelbrot.jvav](src/mandelbrot.jvav) exports a pure function. Given a complex coordinate and an iteration limit, it returns the number of iterations before the squared radius exceeds four. The browser supplies the pixel grid and maps the count to a color.

Build the function from the repository root.

```sh
mamba --emit-wasm examples/webassembly/src/mandelbrot.jvav -o mandelbrot.wasm
```

Call the module from JavaScript in a directory served over HTTP.

```js
const bytes = await fetch("./mandelbrot.wasm").then(response => response.arrayBuffer());
const { instance } = await WebAssembly.instantiate(bytes);
const { escape_time } = instance.exports;
console.log(escape_time(0, 0, 80));
```

To see the whole image, open the [playground](../../docs/wasm.md#build-the-playground), select **Mandelbrot set** and run it. Try changing the initial value of `x` to `0.5`. Keep the function's name and signature so the browser can call it for each pixel.
