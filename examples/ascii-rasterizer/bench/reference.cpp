// C++ counterpart of src/{torus,rasterizer,output}.jvav for the fixed-size benchmark.
#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <numbers>
#include <string_view>
#include <unistd.h>
#include <vector>

constexpr int rings = 48, sides = 24, poses = 600, frames = 10 * poses;
using Ramp = std::array<char, 256>;
struct Vec3 { double x, y, z; };
struct MeshVertex { Vec3 position, normal; };
struct Vertex { double x, y, inv_z, light_over_z; };

double edge(Vertex a, Vertex b, double x, double y) {
    return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x);
}

char stroke(int gx, int gy) {
    if (std::abs(gx) > 2 * std::abs(gy)) return '|';
    if (std::abs(gy) > 2 * std::abs(gx)) return gy > 0 ? '-' : '_';
    return gx * gy > 0 ? '/' : '\\';
}

struct Frame {
    int width, height;
    const Ramp& ramp;
    std::vector<char> text;
    std::vector<double> depth;

    Frame(int w, int h, const Ramp& r)
        : width(w), height(h), ramp(r), text((w + 1) * h, '\n'), depth(w * h) {}

    void clear() {
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                depth[y * width + x] = 0.0;
                text[y * (width + 1) + x] = ' ';
            }
        }
    }

    void triangle(Vertex a, Vertex b, Vertex c) {
        const double area = edge(a, b, c.x, c.y);
        if (std::abs(area) < 1.0e-10) return;
        const int left = std::max(0, int(std::ceil(std::min({a.x, b.x, c.x}) - 0.5)));
        const int right = std::min(width - 1, int(std::floor(std::max({a.x, b.x, c.x}) - 0.5)));
        const int top = std::max(0, int(std::ceil(std::min({a.y, b.y, c.y}) - 0.5)));
        const int bottom = std::min(height - 1, int(std::floor(std::max({a.y, b.y, c.y}) - 0.5)));
        for (int y = top; y <= bottom; ++y) {
            for (int x = left; x <= right; ++x) {
                double px = x + 0.5, py = y + 0.5;
                double wa = edge(b, c, px, py) / area;
                double wb = edge(c, a, px, py) / area;
                double wc = edge(a, b, px, py) / area;
                if (wa < 0.0 || wb < 0.0 || wc < 0.0) continue;
                double inv_z = wa * a.inv_z + wb * b.inv_z + wc * c.inv_z;
                int index = y * width + x;
                if (inv_z <= depth[index]) continue;
                depth[index] = inv_z;
                double light = (wa * a.light_over_z + wb * b.light_over_z + wc * c.light_over_z) / inv_z;
                double shade = std::clamp(light, 0.0, 1.0) * (ramp.size() - 1);
                text[y * (width + 1) + x] = ramp[std::size_t(shade + 0.5)];
            }
        }
    }

    int covered(int x, int y) const {
        if (x < 0 || x >= width || y < 0 || y >= height) return 0;
        return depth[y * width + x] > 0.0;
    }

    void outline() {
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                if (!covered(x, y)) continue;
                int l = covered(x-1, y), r = covered(x+1, y);
                int t = covered(x, y-1), b = covered(x, y+1);
                if (l + r + t + b == 4) continue;
                int tl = covered(x-1, y-1), tr = covered(x+1, y-1);
                int bl = covered(x-1, y+1), br = covered(x+1, y+1);
                int gx = tr + 2*r + br - tl - 2*l - bl;
                int gy = bl + 2*b + br - tl - 2*t - tr;
                if (gx || gy) text[y * (width + 1) + x] = stroke(gx, gy);
            }
        }
    }
};

struct Torus {
    std::vector<MeshVertex> model;
    std::vector<Vertex> vertices;

    Torus() {
        constexpr double tau = 2.0 * std::numbers::pi;
        model.reserve(rings * sides);
        vertices.reserve(rings * sides);
        for (int i = 0; i < rings; ++i) {
            double u = tau * i / rings, cu = std::cos(u), su = std::sin(u);
            for (int j = 0; j < sides; ++j) {
                double v = tau * j / sides, cv = std::cos(v);
                Vec3 n{cu * cv, su * cv, std::sin(v)};
                model.push_back({{cu + 0.42 * n.x, su + 0.42 * n.y, 0.42 * n.z}, n});
            }
        }
    }

    void draw(Frame& frame, double seconds) {
        double tilt = 0.85 + 0.72 * std::sin(1.3 * seconds);
        double roll = -0.45 + 0.8 * seconds;
        double cx = std::cos(tilt), sx = std::sin(tilt), cz = std::cos(roll), sz = std::sin(roll);
        auto rotate = [=](Vec3 p) {
            double y = cx * p.y - sx * p.z;
            return Vec3{cz * p.x - sz * y, sz * p.x + cz * y, sx * p.y + cx * p.z};
        };
        double scale = 1.24 * std::min(0.5 * frame.width, double(frame.height));
        vertices.clear();
        for (auto vertex : model) {
            auto p = rotate(vertex.position), n = rotate(vertex.normal);
            double inv_z = 1.0 / (4.0 + p.z);
            double x = 0.5 * frame.width + 2.0 * scale * p.x * inv_z;
            double y = 0.5 * frame.height - scale * p.y * inv_z;
            double diffuse = -0.48 * n.x + 0.64 * n.y - 0.60 * n.z;
            double light = 0.12 + 0.88 * std::max(0.0, diffuse);
            vertices.push_back({x, y, inv_z, light * inv_z});
        }
        for (int i = 0; i < rings; ++i) {
            int row = i * sides, next_row = ((i + 1) % rings) * sides;
            for (int j = 0; j < sides; ++j) {
                int next = (j + 1) % sides;
                auto a = vertices[row+j], b = vertices[next_row+j];
                auto c = vertices[next_row+next], d = vertices[row+next];
                frame.triangle(a, b, c);
                frame.triangle(a, c, d);
            }
        }
    }
};

bool write_all(const char* data, std::size_t size) {
    while (size) {
        ssize_t n = ::write(STDOUT_FILENO, data, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        size -= n;
    }
    return true;
}

long long now_ns() {
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) std::abort();
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    std::string_view mode = argv[1];
    bool dump = mode == "dump", output = mode == "terminal";
    if (!dump && !output && mode != "pure") return 2;
    Ramp ramp;
    if (!std::ifstream(argv[2], std::ios::binary).read(ramp.data(), ramp.size())) return 1;
    Frame frame(160, 48, ramp);
    Torus mesh;
    const int count = dump ? poses : frames;
    long long start = 0, checksum = 0;
    for (int i = dump ? 0 : -poses; i < count; ++i) {
        if (i == 0) start = now_ns();
        int pose = (i + poses) % poses;
        frame.clear();
        mesh.draw(frame, pose / 60.0);
        frame.outline();
        if (i >= 0) checksum += frame.text[(i * 3571) % frame.text.size()];
        if (output && i != -poses && !write_all("\x1b[48F", 5)) return 1;
        if ((output || dump) && !write_all(frame.text.data(), frame.text.size())) return 1;
    }
    auto elapsed = now_ns() - start;
    if (!dump) std::fprintf(stderr, "%d %lld %lld\n", count, elapsed, checksum);
}
