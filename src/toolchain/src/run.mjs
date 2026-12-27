import { readSync } from "node:fs";
import { readFile } from "node:fs/promises";
import { instantiate, runMain } from "./runtime.mjs";

try {
    const bytes = await readFile(process.argv[2]);
    const instance = await instantiate(bytes, chunk => {
        process.stdout.write(chunk);
    }, {}, {
        input: buffer => readSync(0, buffer),
        writeError: chunk => { process.stderr.write(chunk); }
    });
    const main = instance.exports.main;
    if (typeof main === "function") {
        if (main.length) throw new TypeError("main() must have no parameters");
        const result = await runMain(instance);
        if (result !== undefined && !Number.isInteger(result)) throw new TypeError("main() must return int or void");
        process.exitCode = result ?? 0;
    }
} catch (error) {
    console.error("jvav:", error.message);
    process.exitCode = 1;
}
