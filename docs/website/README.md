# Jvav website

This directory contains the static files served at [jvav.heckerpowered.net](https://jvav.heckerpowered.net/). Edit the HTML, CSS and JavaScript directly. The site needs no package installation or build step.

## Local preview

From the repository root, serve this directory over HTTP.

```sh
python3 -m http.server 4173 --bind 127.0.0.1 --directory docs/website
```

Open [the English homepage](http://127.0.0.1:4173/) or [the Simplified Chinese homepage](http://127.0.0.1:4173/zh/). Serving the directory as the site root lets the browser resolve JavaScript modules and root-relative links.

## Editing a page

| Page | English | Simplified Chinese |
| --- | --- | --- |
| Home | [`index.html`](index.html) | [`zh/index.html`](zh/index.html) |
| Language tour | [`tour/`](tour/) | [`zh/tour/`](zh/tour/) |
| Language design | [`design/`](design/) | [`zh/design/`](zh/design/) |
| Specification | [`specification/`](specification/) | [`zh/specification/`](zh/specification/) |
| Visual studies | [`visuals/`](visuals/) and [`visuals/forms/`](visuals/forms/) | [`zh/visuals/`](zh/visuals/) and [`zh/visuals/forms/`](zh/visuals/forms/) |

Keep the two editions aligned when changing examples, links or explanations. Distinguish proposed language features from behavior that Mamba implements. The site links to its own copy of the [English working draft](documents/J0001.pdf). Updating the [draft sources](../draft/) does not replace that PDF.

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

If the project root is the repository root, set the output directory to `docs/website` instead. Cloudflare manages the custom domain separately from the repository. Forks can use their own domain or the default Pages URL.
