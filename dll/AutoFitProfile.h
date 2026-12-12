#pragma once
// Outline-profile registration for Auto Fit. A side view is identified by
// its outer profile: for each row, the outermost model pixel facing left or
// right, and the outermost photo pixel that differs from the photo's border
// colour. The photo profile is registered to the model profile with a 2D
// similarity, in two robust stages:
//   1. Global: the most protruding profile points are placed together for a
//      grid of scales and turns. The model profile within +-kBand of the
//      model height around its most protruding point is then fitted
//      model->photo (the model set is fixed, so the photo cannot shrink onto
//      it). Candidates are ranked by how much of that band lies within 3
//      canvas pixels of the photo outline.
//   2. Local: photo outline rows within the same band, measured from the
//      photo's most protruding point, are fitted photo->model.
// Both stages minimise soft-L1 nearest-point distances by reweighted ICP.
//
// MEASURED (Dafoe Right view, saved depth frame, build 250): the previous
// exterior-geometry proposal placed the photo a face height too high
// (scale 6.9 points, x 23.5 / y 150 document pixels, turn 8.8 degrees off
// the manual benchmark). This profile fit: 0.37 points, 0.06 / 0.29 px,
// 0.09 degrees, about 0.3 s. Front view unchanged (profile coverage .149 is
// below the .25 floor, so the silhouette/feature result is kept).
// Point-to-line pairing (not point-to-point), sub-pixel photo edges and the
// symmetric final stage each mattered: without them 4.3 pts / 12.5 px,
// then .50 pts / .31 degrees. Rejected alternatives on that capture:
//   - Oriented chamfer against all photo edges: hair and skin texture win at
//     large scales (best score at width 200%).
//   - Exterior-edge oriented chamfer: right basin, but its optimum is 9 px
//     and 2 degrees off the benchmark.
//   - Whole-profile photo->model fits: collapse to a dot without a coverage
//     term; with both directions the forehead and jaw prefer width 140%,
//     while nose, lips and chin prefer the benchmark. Curvature weighting
//     did not change that ranking; the band around the protrusion did.
//   - Gradient-threshold photo outline: stray hair in front of the forehead.
//     Luminance-only masks miss the warm-toned brow; colour distance from
//     the border colour keeps it (K 2.5: fixed-window fit 0.50 points,
//     1.0 / 1.3 px, 0.35 degrees from the benchmark).
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>
#include <ppl.h>

namespace auto_fit_profile {
constexpr double kBand = 0.30;        // half band, fraction of model profile height
constexpr double kColourK = 2.5;      // foreground: colour distance > K * border MAD
constexpr double kCover = 3;          // canvas pixels counted as agreement
// Soft-L1 scale in canvas pixels: the outline's own resolution. MEASURED on
// Dafoe Right (scale points / x px / y px / turn degrees from benchmark):
// 1: .37/.06/.29/.09, 1.5: .28/.17/.02/.18, 2: .56/.48/.26/.19,
// 3: .77/.95/.55/.20, 4: .97/1.46/.73/.18.
constexpr double kRobust = 1;

struct P2 { double x, y; };
// canvas = s * R(angle) * photo + (tx, ty)
struct Pose { double s = 0, angle = 0, tx = 0, ty = 0; };
inline P2 Apply(const Pose& p, P2 a) {
    const double c = cos(p.angle), s = sin(p.angle);
    return {p.s*(c*a.x-s*a.y)+p.tx, p.s*(s*a.x+c*a.y)+p.ty};
}
inline P2 Invert(const Pose& p, P2 a) {
    const double c = cos(p.angle), s = sin(p.angle), x = (a.x-p.tx)/p.s, y = (a.y-p.ty)/p.s;
    return {c*x+s*y, -s*x+c*y};
}

// Nearest profile point for every cell of a grid: exact squared-distance
// transform (Felzenszwalb and Huttenlocher) that also carries the seed cell.
// Grid cells are `cell` units square, so points keep their own units.
struct Nearest {
    int w = 0, h = 0; double cell = 1; std::vector<int> id; const std::vector<P2>* points = nullptr;
    void Build(const std::vector<P2>& pts, int gw, int gh, double cellSize = 1) {
        points = &pts; w = gw; h = gh; cell = cellSize;
        const double inf = 1e18;
        std::vector<int> seed(size_t(w)*h, -1);
        for (int i = 0; i < int(pts.size()); ++i) {
            const int x = std::clamp(int(floor(pts[i].x/cell)), 0, w-1), y = std::clamp(int(floor(pts[i].y/cell)), 0, h-1);
            if (seed[size_t(y)*w+x] < 0) seed[size_t(y)*w+x] = i;
        }
        auto line = [inf](const std::vector<double>& f, std::vector<double>& d, std::vector<int>& arg) {
            const int n = int(f.size()); std::vector<int> v(n); std::vector<double> z(n+1); int k = 0;
            int first = 0; while (first < n && f[first] >= inf) ++first;
            if (first == n) { std::fill(d.begin(), d.end(), inf); std::fill(arg.begin(), arg.end(), -1); return; }
            v[0] = first; z[0] = -1e300; z[1] = 1e300;
            for (int q = first+1; q < n; ++q) {
                if (f[q] >= inf) continue;
                double s;
                for (;;) { const int p = v[k]; s = ((f[q]+double(q)*q)-(f[p]+double(p)*p))/(2.0*(q-p)); if (s > z[k] || !k) break; --k; }
                ++k; v[k] = q; z[k] = s; z[k+1] = 1e300;
            }
            k = 0;
            for (int q = 0; q < n; ++q) { while (z[k+1] < q) ++k; const double dx = q-v[k]; d[q] = dx*dx+f[v[k]]; arg[q] = v[k]; }
        };
        std::vector<double> horizontal(size_t(w)*h); std::vector<int> column(size_t(w)*h);
        concurrency::parallel_for(0, h, [&](int y) {
            std::vector<double> f(w), d(w); std::vector<int> a(w);
            for (int x = 0; x < w; ++x) f[x] = seed[size_t(y)*w+x] >= 0 ? 0 : inf;
            line(f, d, a);
            for (int x = 0; x < w; ++x) { horizontal[size_t(y)*w+x] = d[x]; column[size_t(y)*w+x] = a[x]; }
        });
        id.assign(size_t(w)*h, -1);
        concurrency::parallel_for(0, w, [&](int x) {
            std::vector<double> f(h), d(h); std::vector<int> a(h);
            for (int y = 0; y < h; ++y) f[y] = horizontal[size_t(y)*w+x];
            line(f, d, a);
            for (int y = 0; y < h; ++y) if (a[y] >= 0) {
                const int cx = column[size_t(a[y])*w+x];
                if (cx >= 0) id[size_t(y)*w+x] = seed[size_t(a[y])*w+cx];
            }
        });
    }
    // Nearest point to q (looked up at q clamped into the grid) and its distance.
    int Find(P2 q, double& distance) const {
        const int x = std::clamp(int(floor(q.x/cell)), 0, w-1), y = std::clamp(int(floor(q.y/cell)), 0, h-1);
        const int i = id[size_t(y)*w+x];
        if (i < 0) { distance = 1e30; return -1; }
        distance = hypot((*points)[i].x-q.x, (*points)[i].y-q.y);
        return i;
    }
};

// Outermost foreground per row; side +1 = right, -1 = left. Rows whose
// foreground reaches the facing border are not an outline.
// With a raw value field and its threshold, the edge moves to the linear
// threshold crossing between the outline pixel and its outer neighbour
// when they bracket it (the 5x5/7x7 morphology can move an edge instead).
inline std::vector<P2> RowProfile(const std::vector<unsigned char>& mask, int w, int h, int side,
                                  const std::vector<float>* value = nullptr, double threshold = 0) {
    std::vector<P2> out;
    for (int y = 0; y < h; ++y) {
        const unsigned char* row = mask.data()+size_t(y)*w;
        int lo = -1, hi = -1;
        for (int x = 0; x < w; ++x) if (row[x]) { if (lo < 0) lo = x; hi = x; }
        // Only the facing border matters: the back of a head or the
        // shoulders often run off the far side of a photo or the canvas.
        if (lo < 0 || (side > 0 ? hi >= w-1 : lo <= 0)) continue;
        double x = side > 0 ? hi+1.0 : double(lo);
        if (value) {
            const int in = side > 0 ? hi : lo, outside = side > 0 ? hi+1 : lo-1;
            const double a = (*value)[size_t(y)*w+in], b = (*value)[size_t(y)*w+outside];
            if (a > threshold && b <= threshold) x = in+.5+side*(a-threshold)/(a-b);
        }
        out.push_back({x, y+.5});
    }
    return out;
}

// Square binary erosion/dilation, outside the image counted as background.
inline void Morph(std::vector<unsigned char>& m, int w, int h, int size, bool dilate) {
    const int r = size/2; std::vector<unsigned char> t(m.size());
    // Each pass reads only the previous one, so its rows can run in
    // parallel with the same result (build 485).
    concurrency::parallel_for(0, h, [&](int y) { for (int x = 0; x < w; ++x) {
        bool v = !dilate;
        for (int k = x-r; k <= x+r; ++k) {
            const bool on = k >= 0 && k < w && m[size_t(y)*w+k];
            if (dilate ? on : !on) { v = dilate; break; }
        }
        t[size_t(y)*w+x] = v;
    } });
    concurrency::parallel_for(0, h, [&](int y) { for (int x = 0; x < w; ++x) {
        bool v = !dilate;
        for (int k = y-r; k <= y+r; ++k) {
            const bool on = k >= 0 && k < h && t[size_t(k)*w+x];
            if (dilate ? on : !on) { v = dilate; break; }
        }
        m[size_t(y)*w+x] = v;
    } });
}

// Photo foreground: colour distance from the median 8-pixel border colour
// above kColourK times the border's median absolute distance, then a 5x5
// opening and a 7x7 closing. bgr is 24-bit rows of the given stride.
struct PhotoField { std::vector<unsigned char> mask; std::vector<float> distance; double threshold = 0; };
inline PhotoField PhotoMask(const unsigned char* bgr, int stride, int w, int h) {
    PhotoField field;
    auto& mask = field.mask;
    if (w < 24 || h < 24) return field;
    std::array<std::vector<double>, 3> border;
    auto add = [&](int x, int y) { const unsigned char* p = bgr+size_t(y)*stride+3*x; for (int c = 0; c < 3; ++c) border[c].push_back(p[c]); };
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) if (y < 8 || y >= h-8 || x < 8 || x >= w-8) add(x, y);
    auto median = [](std::vector<double> v) { const size_t n = v.size()/2; std::nth_element(v.begin(), v.begin()+n, v.end()); return v[n]; };
    double bg[3]; for (int c = 0; c < 3; ++c) bg[c] = median(border[c]);
    std::vector<double> spread(border[0].size());
    for (size_t i = 0; i < spread.size(); ++i) spread[i] = sqrt(pow(border[0][i]-bg[0], 2)+pow(border[1][i]-bg[1], 2)+pow(border[2][i]-bg[2], 2));
    const double threshold = field.threshold = kColourK*std::max(median(spread), 2.0);
    mask.assign(size_t(w)*h, 0); field.distance.resize(mask.size());
    concurrency::parallel_for(0, h, [&](int y) { for (int x = 0; x < w; ++x) {
        const unsigned char* p = bgr+size_t(y)*stride+3*x;
        const size_t i = size_t(y)*w+x;
        field.distance[i] = float(sqrt(pow(p[0]-bg[0], 2)+pow(p[1]-bg[1], 2)+pow(p[2]-bg[2], 2)));
        mask[i] = field.distance[i] > threshold;
    } });
    Morph(mask, w, h, 5, false); Morph(mask, w, h, 5, true);
    Morph(mask, w, h, 7, true); Morph(mask, w, h, 7, false);
    return field;
}

// Weighted point-to-line similarity: minimises sum w (n . (A src + t - dst))^2
// with A = [a -b; b a]; linear in (a, b, tx, ty), solved exactly.
inline bool SimilarityToLines(const std::vector<P2>& src, const std::vector<P2>& dst, const std::vector<P2>& normal,
                              const std::vector<double>& w, Pose& out) {
    double m[4][5] = {};
    for (size_t i = 0; i < src.size(); ++i) {
        const double nx = normal[i].x, ny = normal[i].y;
        const double j[4] = {nx*src[i].x+ny*src[i].y, -nx*src[i].y+ny*src[i].x, nx, ny};
        const double rhs = nx*dst[i].x+ny*dst[i].y;
        for (int r = 0; r < 4; ++r) { for (int c = 0; c < 4; ++c) m[r][c] += w[i]*j[r]*j[c]; m[r][4] += w[i]*j[r]*rhs; }
    }
    for (int c = 0; c < 4; ++c) {
        int pivot = c; for (int r = c+1; r < 4; ++r) if (fabs(m[r][c]) > fabs(m[pivot][c])) pivot = r;
        if (fabs(m[pivot][c]) < 1e-12) return false;
        for (int k = 0; k < 5; ++k) std::swap(m[c][k], m[pivot][k]);
        for (int r = 0; r < 4; ++r) if (r != c) { const double f = m[r][c]/m[c][c]; for (int k = c; k < 5; ++k) m[r][k] -= f*m[c][k]; }
    }
    const double a = m[0][4]/m[0][0], b = m[1][4]/m[1][1];
    out.s = hypot(a, b); out.angle = atan2(b, a); out.tx = m[2][4]/m[2][2]; out.ty = m[3][4]/m[3][3];
    return out.s > 0 && std::isfinite(out.s);
}

struct Side {
    int side = 0;
    std::vector<P2> model, photo, band, modelNormal, bandNormal;
    Nearest modelNearest, photoNearest;
    double span = 0; P2 modelTip{}, photoTip{};
};
struct Result { bool ok = false; int side = 0; Pose pose, global; double coverage = 0, globalCoverage = 0; };

// Fraction of the model band within kCover canvas pixels of the photo outline.
inline double Coverage(const Side& d, const Pose& p) {
    if (d.band.empty() || p.s <= 0) return 0;
    int n = 0;
    for (const auto& b : d.band) { double r; if (d.photoNearest.Find(Invert(p, b), r) >= 0 && r*p.s < kCover) ++n; }
    return double(n)/d.band.size();
}

// The model mask is sampled every modelCell canvas pixels; its profile is
// returned in canvas pixels.
inline bool Prepare(Side& d, int side, const std::vector<unsigned char>& model, int mw, int mh, double modelCell,
                    const PhotoField& photo, int pw, int ph) {
    d.side = side;
    d.model = RowProfile(model, mw, mh, side); d.photo = RowProfile(photo.mask, pw, ph, side, &photo.distance, photo.threshold);
    // MEASURED and REJECTED: smoothing the model profile x over rows
    // (binomial 1-4-6-4-1) to remove depth stairs. Four saved Right captures,
    // scale pts / x px before -> after: frame0 .37/.06 -> .41/1.74 (y .29 ->
    // 1.02), frame1 1.11/.85 -> 1.23/1.36, frame2 .59/2.12 -> .45/1.81,
    // frame7 .62/.23 -> .86/.79. It rounds off the nose tip and lip corners
    // that anchor the fit.
    for (auto& p : d.model) { p.x *= modelCell; p.y *= modelCell; }
    if (d.model.size() < 40 || d.photo.size() < 40) return false;
    double y0 = 1e30, y1 = -1e30; size_t tip = 0;
    for (size_t i = 0; i < d.model.size(); ++i) {
        y0 = std::min(y0, d.model[i].y); y1 = std::max(y1, d.model[i].y);
        if (side*d.model[i].x > side*d.model[tip].x) tip = i;
    }
    d.span = y1-y0; d.modelTip = d.model[tip];
    size_t ptip = 0;
    for (size_t i = 0; i < d.photo.size(); ++i) if (side*d.photo[i].x > side*d.photo[ptip].x) ptip = i;
    d.photoTip = d.photo[ptip];
    // Profile normals from neighbouring rows (the profile is in row order).
    d.modelNormal.resize(d.model.size());
    for (size_t i = 0; i < d.model.size(); ++i) {
        const P2 a = d.model[i ? i-1 : 0], b = d.model[std::min(i+1, d.model.size()-1)];
        const double tx = b.x-a.x, ty = b.y-a.y, l = hypot(tx, ty);
        d.modelNormal[i] = l > 0 ? P2{ty/l, -tx/l} : P2{1, 0};
    }
    for (size_t i = 0; i < d.model.size(); ++i)
        if (fabs(d.model[i].y-d.modelTip.y) <= kBand*d.span) { d.band.push_back(d.model[i]); d.bandNormal.push_back(d.modelNormal[i]); }
    if (d.band.size() < 30) return false;
    d.modelNearest.Build(d.model, mw, mh, modelCell); d.photoNearest.Build(d.photo, pw, ph);
    return true;
}

// MEASURED and REJECTED: a cosine taper over the outer 30% of both bands
// (to soften the hard band edges). Saved Right frames 0/1/2/7, scale pts /
// x px / y px / turn deg, hard band -> taper: .37/.06/.29/.09 -> 1.78/3.47/
// 1.02/.11; 1.11/.85/.53/.19 -> .71/1.42/.70/.04; .59/2.12/.12/.44 ->
// .50/3.60/6.73/2.87; .62/.23/.10/.28 -> 1.83/7.86/5.84/2.83. The brow and
// chin rows at the band edges pin scale and turn.
// Reweighted ICP with soft-L1 weights; modelToPhoto pairs every band point
// with its nearest photo point, otherwise the given photo points are paired
// with their nearest model points.
inline Pose Icp(const Side& d, Pose p, double f, bool modelToPhoto, const std::vector<P2>& photoPoints) {
    std::vector<P2> src, dst, normal; std::vector<double> w;
    // Point-to-line pairs let points slide along the outline, as a fit to
    // the nearest-point distance does; point-to-point pairs stick to the
    // sparse row samples (band stage coverage 0.376 vs 0.48 on Dafoe Right).
    auto pair = [&](P2 photoPoint, P2 modelPoint, P2 n) {
        const P2 c = Apply(p, photoPoint); const double r = n.x*(c.x-modelPoint.x)+n.y*(c.y-modelPoint.y);
        src.push_back(photoPoint); dst.push_back(modelPoint); normal.push_back(n); w.push_back(1/sqrt(1+r*r/(f*f)));
    };
    for (int it = 0; it < 200; ++it) {
        src.clear(); dst.clear(); normal.clear(); w.clear();
        if (modelToPhoto) {
            for (size_t k = 0; k < d.band.size(); ++k) {
                double r; const int i = d.photoNearest.Find(Invert(p, d.band[k]), r); if (i < 0) continue;
                pair(d.photo[i], d.band[k], d.bandNormal[k]);
            }
        }
        if (!photoPoints.empty()) {
            for (const auto& q : photoPoints) {
                double r; const int i = d.modelNearest.Find(Apply(p, q), r); if (i < 0) continue;
                pair(q, d.model[i], d.modelNormal[i]);
            }
        }
        Pose next;
        if (src.size() < 20 || !SimilarityToLines(src, dst, normal, w, next)) break;
        const double change = fabs(log(next.s/p.s))*d.span+fabs(next.angle-p.angle)*d.span+hypot(next.tx-p.tx, next.ty-p.ty);
        p = next;
        if (change < 1e-4) break;
    }
    return p;
}

inline Result FitSide(const Side& d, double nominalScale) {
    Result result; result.side = d.side;
    struct Candidate { double score; Pose pose; };
    std::vector<Candidate> grid;
    for (int i = 0; i < 60; ++i) for (int a = 0; a <= 16; ++a) {
        Pose p; p.s = nominalScale*exp(log(.3)+i*(log(3.0)-log(.3))/59); p.angle = (-20+2.5*a)*3.141592653589793/180;
        const P2 at = Apply({p.s, p.angle, 0, 0}, d.photoTip); p.tx = d.modelTip.x-at.x; p.ty = d.modelTip.y-at.y;
        grid.push_back({0, p});
    }
    concurrency::parallel_for(size_t(0), grid.size(), [&](size_t g) {
        double total = 0;
        for (const auto& b : d.band) { double r; d.photoNearest.Find(Invert(grid[g].pose, b), r); total += std::min(r*grid[g].pose.s, 10.0); }
        grid[g].score = total/d.band.size();
    });
    std::stable_sort(grid.begin(), grid.end(), [](const Candidate& a, const Candidate& b) { return a.score < b.score; });
    grid.resize(std::min<size_t>(8, grid.size()));
    std::vector<double> cover(grid.size());
    concurrency::parallel_for(size_t(0), grid.size(), [&](size_t g) {
        Pose p = Icp(d, grid[g].pose, 8, true, {});
        p = Icp(d, p, kRobust, true, {});
        grid[g].pose = p; cover[g] = Coverage(d, p);
    });
    const size_t best = std::max_element(cover.begin(), cover.end())-cover.begin();
    Pose p = grid[best].pose;
    result.global = p; result.globalCoverage = cover[best];
    for (int outer = 0; outer < 6; ++outer) {
        const double half = kBand*d.span/p.s;
        std::vector<P2> selected;
        for (const auto& q : d.photo) if (fabs(q.y-d.photoTip.y) <= half) selected.push_back(q);
        if (selected.size() < 20) break;
        p = Icp(d, p, kRobust, true, selected);
    }
    result.pose = p; result.coverage = Coverage(d, p);
    result.ok = std::isfinite(p.s) && p.s > 0 && std::isfinite(result.coverage);
    return result;
}
} // namespace auto_fit_profile
