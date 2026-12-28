# Jvav website

This directory contains the static files served at [jvav.heckerpowered.net](https://jvav.heckerpowered.net/). Edit the HTML, CSS and JavaScript directly. The reference combines a snapshot of the draft with a generated library index. Python 3.10 or later is sufficient. No packages are required.

## Local preview

From the repository root, serve the checked-in site over HTTP.

```sh
python3 -m http.server 4173 --bind 127.0.0.1 --directory docs/website
```

Open [the English homepage](http://127.0.0.1:4173/) or [the Simplified Chinese homepage](http://127.0.0.1:4173/zh/). Serving the directory as the site root lets the browser resolve JavaScript modules and root-relative links.

## Playground

Open [the playground](playground/) directly or use **Try Jvav** on the homepage. The tutorial loads the same editor on demand. A lesson's **Run** button passes the visible source to a same-origin frame. Closing the frame releases its workers. Edited examples stay in memory until you leave the page.

The static distribution lives in `playground/`. To refresh it, build the `mamba_web` target in the compiler checkout as described in `docs/wasm.md`. Copy the **contents** of its `build/web/playground/` directory here, including licenses. Publish the JavaScript and Wasm files together. The site uses no compiler service or npm build step.

When changing tutorial examples or updating the compiler, run the complete examples through that distribution and compare stdout with the adjacent expected output in both languages. Keep the matching code IDs in `playground.js`. Exclude partial listings, intentional diagnostics and examples requiring a separate project or host services.

## Editing a page

| Page | English | Simplified Chinese |
| --- | --- | --- |
| Home | [`index.html`](index.html) | [`zh/index.html`](zh/index.html) |
| Language tutorial | [`tutorial/`](tutorial/) | [`zh/tutorial/`](zh/tutorial/) |
| Standard library guide | [`tutorial/imports/`](tutorial/imports/) | [`zh/tutorial/imports/`](zh/tutorial/imports/) |
| Reference | [`reference/`](reference/) | [`zh/reference/`](zh/reference/) |
| Visual studies | [`visuals/`](visuals/) and [`visuals/forms/`](visuals/forms/) | [`zh/visuals/`](zh/visuals/) and [`zh/visuals/forms/`](zh/visuals/forms/) |

Keep the two editions aligned when changing examples, links or explanations. Distinguish proposed language features from behavior that Mamba implements. The site links to its own copy of the [English](documents/J0001R1.pdf) and [Chinese](documents/J0001R1-zh-CN.pdf) working drafts. Updating the [draft sources](../draft/) does not replace those PDFs.

The tutorial includes the language tour, case studies and design proposals. The old `tour/` and `design/` routes forward bookmarked sections to their corresponding lessons. Keep the redirect maps in both languages up to date when moving a lesson.

Each tutorial page contains one lesson. The first lesson lives in `tutorial/index.html`. Other lessons use `tutorial/<slug>/index.html` and the same paths under `zh/`. Both editions share `tutorial/tutorial.css` and `tutorial/tutorial.js`. Keep the slug, article ID and `data-lesson` in sync for language switching and old fragment links.

When adding or reordering a lesson, update the contents in each page and the adjacent `rel="prev"` and `rel="next"` links in both editions. Keep explicit `index.html` links so local file previews work.

Load `corners.css` after page styles. It uses superelliptic corners for a smooth curvature transition into straight edges. For browsers without `corner-shape`, include new rounded components in the mask fallback and set `--corner` to the cutout size.

## Reference

The two editions of `reference/index.html` share `api/reference.js` and `api/reference.css`. Open `?view=contents` for the specification, `?clause=except.optional` for a clause, `?issue=O12` for an open question or `?view=modules` for the alphabetical index. The former `api/` and `specification/` paths forward old bookmarks.

To refresh both tracked `reference/rules.js` files from the bilingual TeX sources, run `python3 tools/website/generate_reference.py` at the repository root. Use `--root /path/to/Jvav` to take the draft from a separate checkout. Keep the chapter groups, subject links and keywords in `api/reference.js` aligned with the draft. The PDF page maps belong to the bundled editions and only change when replacing those files.

## Standard library documentation

Use the guide for tasks, worked examples and failure cases. Keep the searchable list in `tutorial/imports/index.html` and its translation in sync. Both courses use the same URL structure. Keep old lesson fragments in `tutorial/tutorial.js` when moving a chapter between courses.

The [generator](../../tools/website/generate_api.py) reads Mamba's bundled module list, the declarations in `src/stdlib` and the language server's Chinese documentation catalog. For comments missing from the language server catalog, the generator also reads [supplementary Chinese translations](../../tools/website/zh-CN.json). Use the exact English comment as the key, with a space between wrapped lines and a blank line between paragraphs. The language server translation takes precedence. Regenerate the index after editing any of these inputs. To preview the library from a different checkout, pass `--root /path/to/Jvav`. The default output is always `docs/website/api/library.js` in the checkout containing the script. Commit this snapshot with the corresponding reference updates. A deployment uses the reviewed snapshot even when the compiler checkout has a different standard library.

The index documents APIs for application authors across compiler targets. It groups overloads by qualified name and lists members under their declaring type. Public platform bindings and intrinsics belong here. Device adapters, runtime hooks and internal protocol state stay out of the catalog. When adding an API to a namespace listed in `PUBLIC_ROOTS`, add its top-level name there. Members and overloads follow automatically. Keep public aliases such as `std.io.filesystem.file_info` accessible under the name an application imports.

The generator skips private, protected, internal and deleted declarations. It does not instantiate templates, resolve conditional availability or enumerate operations supplied only by instruction tables. Source locations are relative to `src/stdlib`. Link to a namespace with `?module=std.io` or to a group with `?symbol=std.io.println`.

## Deployment

The [GitHub Pages workflow](../../.github/workflows/deploy.yml) publishes `docs/website/` on pushes to `main`. Maintainers can also start the workflow manually.

For Cloudflare Pages, use the following settings for a [static HTML site](https://developers.cloudflare.com/pages/framework-guides/deploy-anything/).

| Setting | Value |
| --- | --- |
| Framework preset | None |
| Production branch | `main` |
| Root directory | `docs/website` |
| Build command | `exit 0` |
| Build output directory | `.` |

If the project root is the repository root, keep the same build command and set the output directory to `docs/website` instead. Cloudflare manages the custom domain separately from the repository. Forks can use their own domain or the default Pages URL.
