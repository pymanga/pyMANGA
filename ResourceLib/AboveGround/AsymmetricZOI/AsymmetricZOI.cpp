// ResourceLib/AboveGround/AsymmetricZOI/AsymmetricZOI.cpp
//
// Summary
// -------
// Pybind11 C++ core for the Asymmetric Zone of Influence (ZOI) above-ground
// competition model. For each grid cell, the tallest competing plant "wins"
// according to a crown height profile.
//
// Important
// ---------
// This C++ module mirrors the Python AsymmetricZOI logic, including support for
// cylindrical above-ground plant geometry. For cylinder geometries, the plant
// height is constant within the above-ground radius:
//
//     height = h_stem
//
// For non-cylinder geometries, the legacy crown logic is used:
//
//     curved crown: height = h_stem + sqrt(4 * r_ag^2 - distance^2)
//     flat crown  : height = h_stem + 2 * r_ag
//
// The per-plant aboveground resource factor is computed as:
//
//     wins / crown_area
//
// Notes
// -----
// - Inputs are provided as NumPy arrays from Python.
// - All internal computation uses double precision to match the Python path.
// - Rectilinear non-decreasing grids use exact per-plant bounding-box pruning
//   (with periodic wrap splitting into up to two ordered index intervals per
//   axis when periodic is enabled); arbitrary 2D grids fall back to full-grid
//   traversal.
// - Optional periodic boundary conditions (periodic, lx, ly) apply the minimum
//   image convention to match ResourceModel.wrapDistance in Python.
// - OpenMP parallelizes large per-plant cell updates using num_threads()
//   without mutating process-global OpenMP thread settings.
// - n_threads is used if > 0; otherwise the OpenMP runtime maximum is used
//   (respecting OMP_NUM_THREADS).
//
// Safety / Validation
// -------------------
// - Consistency checks for array sizes and grid shapes.
// - Detects oversize grids for 32-bit indexing safety.
// - Throws on NaN in the final result to surface unexpected conditions.

#include <pybind11/pybind11.h>
#include <pybind11/numpy.h>
#include <pybind11/stl.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace py = pybind11;

#ifdef _OPENMP
  #include <omp.h>
#endif

namespace {

struct IndexRange {
    int lo;
    int hi;
};

struct AxisWindow {
    IndexRange ranges[2];
    int count;
};

void merge_axis_range(AxisWindow& window, int lo, int hi, int n) {
    if (lo > hi) {
        return;
    }
    if (window.count == 0) {
        window.ranges[0] = {lo, hi};
        window.count = 1;
        return;
    }

    for (int k = 0; k < window.count; ++k) {
        if (lo <= window.ranges[k].hi + 1 && hi >= window.ranges[k].lo - 1) {
            window.ranges[k].lo = std::min(window.ranges[k].lo, lo);
            window.ranges[k].hi = std::max(window.ranges[k].hi, hi);
            if (window.count == 2 && window.ranges[0].hi + 1 >= window.ranges[1].lo) {
                window.ranges[0].lo = std::min(window.ranges[0].lo, window.ranges[1].lo);
                window.ranges[0].hi = std::max(window.ranges[0].hi, window.ranges[1].hi);
                window.count = 1;
            }
            return;
        }
    }

    if (window.count == 1) {
        if (hi < window.ranges[0].lo) {
            window.ranges[1] = window.ranges[0];
            window.ranges[0] = {lo, hi};
        } else {
            window.ranges[1] = {lo, hi};
        }
        window.count = 2;
        return;
    }

    window.ranges[0] = {0, n - 1};
    window.count = 1;
}

int axis_window_size(const AxisWindow& window) {
    int total = 0;
    for (int k = 0; k < window.count; ++k) {
        total += std::max(0, window.ranges[k].hi - window.ranges[k].lo + 1);
    }
    return total;
}

double min_axis_delta_sq(
    const std::vector<double>& coords,
    double pos,
    bool periodic,
    double period
) {
    const int n = static_cast<int>(coords.size());
    auto delta_sq = [&](int idx) {
        double d = coords[idx] - pos;
        if (periodic) {
            d -= period * std::round(d / period);
        }
        return d * d;
    };

    if (!std::isfinite(pos)) {
        double best = std::numeric_limits<double>::infinity();
        for (int idx = 0; idx < n; ++idx) {
            best = std::min(best, delta_sq(idx));
        }
        return best;
    }

    if (!periodic) {
        auto it = std::lower_bound(coords.begin(), coords.end(), pos);
        const int lb = static_cast<int>(it - coords.begin());
        double best = std::numeric_limits<double>::infinity();
        if (lb < n) {
            best = std::min(best, delta_sq(lb));
        }
        if (lb > 0) {
            best = std::min(best, delta_sq(lb - 1));
        }
        return best;
    }

    const double base = coords[0];
    const double rel = pos - base;
    if (!std::isfinite(rel) || std::abs(rel / period) > 1e12) {
        double best = std::numeric_limits<double>::infinity();
        for (int idx = 0; idx < n; ++idx) {
            best = std::min(best, delta_sq(idx));
        }
        return best;
    }

    double pos_rel = rel - period * std::floor(rel / period);
    if (pos_rel < 0.0) {
        pos_rel += period;
    }
    if (pos_rel >= period) {
        pos_rel = 0.0;
    }
    const double pos_mod = base + pos_rel;

    auto it = std::lower_bound(coords.begin(), coords.end(), pos_mod);
    const int lb = static_cast<int>(it - coords.begin());

    double best = std::min(delta_sq(0), delta_sq(n - 1));
    if (lb < n) {
        best = std::min(best, delta_sq(lb));
    }
    if (lb > 0) {
        best = std::min(best, delta_sq(lb - 1));
    }
    return best;
}

AxisWindow compute_axis_window(
    const std::vector<double>& coords,
    double pos,
    double radius,
    bool periodic,
    double period
) {
    AxisWindow window{{{0, -1}, {0, -1}}, 0};
    const int n = static_cast<int>(coords.size());
    if (n <= 0) {
        return window;
    }

    if (!std::isfinite(pos) || !std::isfinite(radius)) {
        window.ranges[0] = {0, n - 1};
        window.count = 1;
        return window;
    }

    if (radius < 0.0) {
        return window;
    }

    auto inside = [&](int idx) {
        double delta = coords[idx] - pos;
        if (periodic) {
            delta -= period * std::round(delta / period);
        }
        return radius >= std::sqrt(delta * delta);
    };

    auto collect_around_center = [&](double center) {
        auto lb_it = std::lower_bound(coords.begin(), coords.end(), center - radius);
        auto ub_it = std::upper_bound(coords.begin(), coords.end(), center + radius);
        int lo = static_cast<int>(lb_it - coords.begin());
        int hi = static_cast<int>(ub_it - coords.begin()) - 1;

        while (lo > 0 && inside(lo - 1)) {
            --lo;
        }
        while (hi + 1 < n && inside(hi + 1)) {
            ++hi;
        }
        while (lo <= hi && !inside(lo)) {
            ++lo;
        }
        while (lo <= hi && !inside(hi)) {
            --hi;
        }

        merge_axis_range(window, lo, hi, n);
    };

    if (!periodic) {
        collect_around_center(pos);
        return window;
    }

    if (radius >= 0.5 * period) {
        window.ranges[0] = {0, n - 1};
        window.count = 1;
        return window;
    }

    const double base = coords[0];
    const double rel = pos - base;
    if (!std::isfinite(rel) || std::abs(rel / period) > 1e12) {
        window.ranges[0] = {0, n - 1};
        window.count = 1;
        return window;
    }

    double pos_rel = rel - period * std::floor(rel / period);
    if (pos_rel < 0.0) {
        pos_rel += period;
    }
    if (pos_rel >= period) {
        pos_rel = 0.0;
    }
    const double pos_mod = base + pos_rel;

    collect_around_center(pos_mod - period);
    collect_around_center(pos_mod);
    collect_around_center(pos_mod + period);
    return window;
}

inline int update_canopy_cell(
    int idx,
    double d2,
    int plant_idx,
    double h,
    double r,
    double r2,
    bool cylinder,
    bool curved_crown,
    double* canopy,
    int32_t* winner
) {
    const double dist = std::sqrt(d2);
    if (r >= dist) {
        double cell_h;
        if (cylinder) {
            cell_h = h;
        } else if (curved_crown) {
            cell_h = h + std::sqrt(std::max(0.0, 4.0 * r2 - d2));
        } else {
            cell_h = h + 2.0 * r;
        }

        // Strict tie-break matches Python:
        // indices = np.where(np.less(canopy_height, my_height))
        if (cell_h > canopy[idx]) {
            canopy[idx] = cell_h;
            winner[idx] = plant_idx;
        }
        return 1;
    }
    return 0;
}

}  // namespace


// compute_aboveground_resources
// Parameters
//   xe, ye       : 1D (n_plants) arrays of plant positions
//   h_stem       : 1D (n_plants) stem/base heights or cylinder heights
//   r_ag         : 1D (n_plants) above-ground/crown radii
//   is_cylinder  : 1D (n_plants) bool array;
//                  true  -> cylindrical saltmarsh geometry, height = h_stem
//                  false -> legacy crown geometry
//   grid_x/y     : 2D coordinate arrays for the grid
//   curved_crown : if true, curved crown profile h + sqrt(4 r^2 - d^2);
//                  else flat h + 2r
//   mesh_size    : grid mesh size (retained for API compatibility)
//   n_threads    : OpenMP thread count; -1 -> auto
//   periodic     : enable periodic boundary conditions (default: false)
//   lx, ly       : domain extents used when periodic is true
// Returns
//   1D (n_plants) float64 array with per-plant aboveground resource factor
py::array_t<double> compute_aboveground_resources(
    py::array_t<double, py::array::c_style | py::array::forcecast> xe,
    py::array_t<double, py::array::c_style | py::array::forcecast> ye,
    py::array_t<double, py::array::c_style | py::array::forcecast> h_stem,
    py::array_t<double, py::array::c_style | py::array::forcecast> r_ag,
    py::array_t<bool,   py::array::c_style | py::array::forcecast> is_cylinder,
    py::array_t<double, py::array::c_style | py::array::forcecast> grid_x,
    py::array_t<double, py::array::c_style | py::array::forcecast> grid_y,
    bool curved_crown,
    double mesh_size,
    int n_threads = -1, /* -1 -> auto */
    bool periodic = false,
    double lx = 0.0,
    double ly = 0.0
) {
    (void)mesh_size;

    // Basic input validation & grid bookkeeping
    if (
        ye.size() != xe.size() ||
        h_stem.size() != xe.size() ||
        r_ag.size() != xe.size() ||
        is_cylinder.size() != xe.size()
    ) {
        throw std::invalid_argument(
            "xe, ye, h_stem, r_ag, and is_cylinder must have same length"
        );
    }

    if (xe.size() > INT32_MAX) {
        throw std::runtime_error("too many plants for 32-bit indexing");
    }
    const int n_plants = static_cast<int>(xe.size());

    if (grid_x.ndim() != 2 || grid_y.ndim() != 2) {
        throw std::invalid_argument("grid_x and grid_y must be 2D");
    }

    if (
        grid_x.shape(0) != grid_y.shape(0) ||
        grid_x.shape(1) != grid_y.shape(1)
    ) {
        throw std::invalid_argument("grid_x and grid_y must have same shape");
    }

    const py::ssize_t raw_gy = grid_x.shape(0);
    const py::ssize_t raw_gx = grid_x.shape(1);
    if (
        raw_gy <= 0 ||
        raw_gx <= 0 ||
        raw_gy > INT32_MAX ||
        raw_gx > INT32_MAX ||
        static_cast<long long>(raw_gy) * static_cast<long long>(raw_gx) > INT32_MAX
    ) {
        throw std::runtime_error("grid too large for 32-bit indexing");
    }

    const int gy = static_cast<int>(raw_gy);
    const int gx = static_cast<int>(raw_gx);
    const int grid_size = gy * gx;

    if (periodic && (!std::isfinite(lx) || !std::isfinite(ly) || lx <= 0.0 || ly <= 0.0)) {
        throw std::invalid_argument(
            "lx and ly must be finite positive numbers when periodic is true"
        );
    }

    if (n_plants == 0) {
        return py::array_t<double>(0);
    }

    int thread_count = 1;
#ifdef _OPENMP
    omp_set_dynamic(0);
    thread_count = (n_threads > 0) ? n_threads : omp_get_max_threads();
    thread_count = std::max(1, thread_count);
#else
    (void)n_threads;
#endif

    // Raw pointers for tight loops
    const double* px = xe.data();
    const double* py_ = ye.data();
    const double* ph = h_stem.data();
    const double* pr = r_ag.data();
    const bool* pcyl = is_cylinder.data();

    const double* pgx = grid_x.data();
    const double* pgy = grid_y.data();

    // Detect whether (grid_x, grid_y) is a non-decreasing rectilinear grid.
    bool is_rectilinear = true;
    std::vector<double> x_coords(static_cast<std::size_t>(gx));
    std::vector<double> y_coords(static_cast<std::size_t>(gy));

    for (int col = 0; col < gx; ++col) {
        const double val = pgx[col];
        if (!std::isfinite(val) || (col > 0 && val < x_coords[col - 1])) {
            is_rectilinear = false;
            break;
        }
        x_coords[col] = val;
    }

    if (is_rectilinear) {
        for (int row = 0; row < gy; ++row) {
            const double val = pgy[row * gx];
            if (!std::isfinite(val) || (row > 0 && val < y_coords[row - 1])) {
                is_rectilinear = false;
                break;
            }
            y_coords[row] = val;
        }
    }

    if (is_rectilinear) {
        for (int row = 0; row < gy && is_rectilinear; ++row) {
            const double expected_y = y_coords[row];
            const int row_offset = row * gx;
            for (int col = 0; col < gx; ++col) {
                if (
                    pgx[row_offset + col] != x_coords[col] ||
                    pgy[row_offset + col] != expected_y
                ) {
                    is_rectilinear = false;
                    break;
                }
            }
        }
    }

    if (is_rectilinear && periodic) {
        const double x_span = x_coords[gx - 1] - x_coords[0];
        const double y_span = y_coords[gy - 1] - y_coords[0];
        if (x_span >= lx || y_span >= ly) {
            is_rectilinear = false;
        }
    }

    // Working buffers
    // canopy     : tallest crown/cylinder height found for each grid cell
    // winner     : index of plant currently owning the cell, -1 = none
    // crown_area : per-plant number of grid cells within its footprint
    // wins       : per-plant number of cells where this plant is tallest
    std::vector<double> canopy(static_cast<std::size_t>(grid_size), 0.0);
    std::vector<int32_t> winner(static_cast<std::size_t>(grid_size), -1);
    std::vector<double> crown_area(static_cast<std::size_t>(n_plants), 0.0);
    std::vector<double> wins(static_cast<std::size_t>(n_plants), 0.0);

    // Main loop: for each plant, update canopy winners over its crown/cylinder footprint
    for (int i = 0; i < n_plants; ++i) {
        const double x = px[i];
        const double y = py_[i];
        const double h = ph[i];
        double r = pr[i];
        const bool cylinder = pcyl[i];

        // Per-plant minimum distance to nearest grid cell center.
        // Mirrors Python:
        //     min_distance = np.min(distance)
        //     if crown_radius < min_distance: crown_radius = min_distance
        double min_dist;
        if (is_rectilinear) {
            const double min_dx2 = min_axis_delta_sq(x_coords, x, periodic, lx);
            const double min_dy2 = min_axis_delta_sq(y_coords, y, periodic, ly);
            min_dist = std::sqrt(min_dx2 + min_dy2);
        } else {
            double min_d2 = std::numeric_limits<double>::infinity();
            for (int idx = 0; idx < grid_size; ++idx) {
                double dx = pgx[idx] - x;
                double dy = pgy[idx] - y;
                if (periodic) {
                    dx -= lx * std::round(dx / lx);
                    dy -= ly * std::round(dy / ly);
                }
                const double d2 = dx * dx + dy * dy;
                if (d2 < min_d2) {
                    min_d2 = d2;
                }
            }
            min_dist = std::sqrt(min_d2);
        }

        if (r < min_dist) {
            r = min_dist;
        }

        const double r2 = r * r;
        int local = 0;
        double* pcanopy = canopy.data();
        int32_t* pwinner = winner.data();

        if (is_rectilinear) {
            const AxisWindow x_win = compute_axis_window(x_coords, x, r, periodic, lx);
            const AxisWindow y_win = compute_axis_window(y_coords, y, r, periodic, ly);
            const int total_rows = axis_window_size(y_win);
            const int total_cols = axis_window_size(x_win);
            const long long box_cells =
                static_cast<long long>(total_rows) * static_cast<long long>(total_cols);

            if (total_rows > 0 && total_cols > 0) {
                if (thread_count > 1 && box_cells >= 4096 && total_rows >= 2) {
                    const int n_y0 = y_win.ranges[0].hi - y_win.ranges[0].lo + 1;
#ifdef _OPENMP
                    #pragma omp parallel for num_threads(thread_count) schedule(static) reduction(+:local)
#endif
                    for (int row_i = 0; row_i < total_rows; ++row_i) {
                        const int row = (row_i < n_y0)
                            ? (y_win.ranges[0].lo + row_i)
                            : (y_win.ranges[1].lo + (row_i - n_y0));
                        double dy = y_coords[row] - y;
                        if (periodic) {
                            dy -= ly * std::round(dy / ly);
                        }
                        const double dy2 = dy * dy;
                        const int row_offset = row * gx;

                        for (int xr = 0; xr < x_win.count; ++xr) {
                            const int col_lo = x_win.ranges[xr].lo;
                            const int col_hi = x_win.ranges[xr].hi;
                            for (int col = col_lo; col <= col_hi; ++col) {
                                double dx = x_coords[col] - x;
                                if (periodic) {
                                    dx -= lx * std::round(dx / lx);
                                }
                                local += update_canopy_cell(
                                    row_offset + col, dx * dx + dy2, i,
                                    h, r, r2, cylinder, curved_crown, pcanopy, pwinner
                                );
                            }
                        }
                    }
                } else if (thread_count > 1 && box_cells >= 4096 && total_rows == 1) {
                    const int row = y_win.ranges[0].lo;
                    double dy = y_coords[row] - y;
                    if (periodic) {
                        dy -= ly * std::round(dy / ly);
                    }
                    const double dy2 = dy * dy;
                    const int row_offset = row * gx;
                    const int n_x0 = x_win.ranges[0].hi - x_win.ranges[0].lo + 1;
#ifdef _OPENMP
                    #pragma omp parallel for num_threads(thread_count) schedule(static) reduction(+:local)
#endif
                    for (int col_i = 0; col_i < total_cols; ++col_i) {
                        const int col = (col_i < n_x0)
                            ? (x_win.ranges[0].lo + col_i)
                            : (x_win.ranges[1].lo + (col_i - n_x0));
                        double dx = x_coords[col] - x;
                        if (periodic) {
                            dx -= lx * std::round(dx / lx);
                        }
                        local += update_canopy_cell(
                            row_offset + col, dx * dx + dy2, i,
                            h, r, r2, cylinder, curved_crown, pcanopy, pwinner
                        );
                    }
                } else {
                    for (int yr = 0; yr < y_win.count; ++yr) {
                        const int row_lo = y_win.ranges[yr].lo;
                        const int row_hi = y_win.ranges[yr].hi;
                        for (int row = row_lo; row <= row_hi; ++row) {
                            double dy = y_coords[row] - y;
                            if (periodic) {
                                dy -= ly * std::round(dy / ly);
                            }
                            const double dy2 = dy * dy;
                            const int row_offset = row * gx;

                            for (int xr = 0; xr < x_win.count; ++xr) {
                                const int col_lo = x_win.ranges[xr].lo;
                                const int col_hi = x_win.ranges[xr].hi;
                                for (int col = col_lo; col <= col_hi; ++col) {
                                    double dx = x_coords[col] - x;
                                    if (periodic) {
                                        dx -= lx * std::round(dx / lx);
                                    }
                                    local += update_canopy_cell(
                                        row_offset + col, dx * dx + dy2, i,
                                        h, r, r2, cylinder, curved_crown, pcanopy, pwinner
                                    );
                                }
                            }
                        }
                    }
                }
            }
        } else {
            // Iterate all grid cells; compare using sqrt(d2) to match Python.
            // Python:
            //     bools = crown_radius >= distance
#ifdef _OPENMP
            #pragma omp parallel for num_threads(thread_count) schedule(static) reduction(+:local)
#endif
            for (int idx = 0; idx < grid_size; ++idx) {
                double dx = pgx[idx] - x;
                double dy = pgy[idx] - y;
                if (periodic) {
                    dx -= lx * std::round(dx / lx);
                    dy -= ly * std::round(dy / ly);
                }
                local += update_canopy_cell(
                    idx, dx * dx + dy * dy, i,
                    h, r, r2, cylinder, curved_crown, pcanopy, pwinner
                );
            }
        }

        crown_area[i] = static_cast<double>(local);
    }

    // Accumulate wins per plant from the winner map
    for (int idx = 0; idx < grid_size; ++idx) {
        int w = winner[idx];
        if (w >= 0) {
            wins[w] += 1.0;
        }
    }

    // Normalize to get per-plant resource factor; NaN guard
    py::array_t<double> out(n_plants);
    auto o = out.mutable_unchecked<1>();

    for (int i = 0; i < n_plants; ++i) {
        double denom = crown_area[i];

        o(i) = (denom > 0.0)
            ? (wins[i] / denom)
            : std::numeric_limits<double>::quiet_NaN();

        if (o(i) != o(i)) {
            throw std::runtime_error(
                "NaN detected in aboveground_resources for plants at index: " +
                std::to_string(i)
            );
        }
    }

    return out;
}


// pybind11 module declaration
// Exposes the function compute_aboveground_resources to Python.
PYBIND11_MODULE(asymzoi, m) {
    m.doc() = "Asymmetric ZOI CPP core matching Python AsymmetricZOI logic";

    m.def(
        "compute_aboveground_resources",
        &compute_aboveground_resources,
        py::arg("xe"),
        py::arg("ye"),
        py::arg("h_stem"),
        py::arg("r_ag"),
        py::arg("is_cylinder"),
        py::arg("grid_x"),
        py::arg("grid_y"),
        py::arg("curved_crown"),
        py::arg("mesh_size"),
        py::arg("n_threads") = -1,
        py::arg("periodic") = false,
        py::arg("lx") = 0.0,
        py::arg("ly") = 0.0
    );
}
