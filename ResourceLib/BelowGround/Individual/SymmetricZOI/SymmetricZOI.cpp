// ResourceLib/BelowGround/Individual/SymmetricZOI/SymmetricZOI.cpp
//
// Summary
// -------
// Pybind11 C++ core for the Symmetric Zone of Influence (ZOI) below-ground
// competition model. Plants share grid cells proportionally when their root
// zones overlap. The per-plant belowground resource factor is computed as:
//
//     plant_wins / plant_counts
//
// where plant_wins is the sum of 1/n for each occupied cell (n = number of
// plants sharing that cell).
//
// Notes
// -----
// - Inputs are provided as NumPy arrays (float64) from Python.
// - All internal computation uses double precision to match the Python path.
// - OpenMP (if available) parallelizes across contiguous, work-balanced plant
//   ranges inside a single parallel region using thread-private occupied-cell
//   buffers, a deterministic integer count merge, and fixed ascending-index
//   floating-point accumulation per plant. Results are bitwise identical across
//   thread counts.
// - Rectilinear non-decreasing grids use exact per-plant bounding-box pruning
//   (with periodic wrap splitting into up to two ordered index intervals per
//   axis when periodic is enabled) that preserves ascending grid-index order;
//   arbitrary 2D grids fall back to full-grid traversal.
// - Optional periodic boundary conditions (periodic, lx, ly) apply the minimum
//   image convention to match ResourceModel.wrapDistance in Python.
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
#include <utility>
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

struct PlantWindow {
    AxisWindow x;
    AxisWindow y;
};

struct SymmetricZOIWorkspace {
    std::vector<double> x_coords;
    std::vector<double> y_coords;
    std::vector<int> cell_plant_count;
    std::vector<PlantWindow> windows;
    std::vector<std::uint64_t> cumulative_work;
    std::vector<int> boundaries;
    std::vector<std::vector<int>> occupied_cells;
    std::vector<std::size_t> cell_begin;
    std::vector<std::size_t> cell_end;
    std::vector<double> plant_counts;
    std::vector<double> plant_wins;
};

SymmetricZOIWorkspace& get_workspace() {
    static thread_local SymmetricZOIWorkspace workspace;
    return workspace;
}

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

    // Fallback to the full axis if more than two disjoint ranges occur.
    window.ranges[0] = {0, n - 1};
    window.count = 1;
}

std::uint64_t axis_window_size(const AxisWindow& window) {
    std::uint64_t total = 0;
    for (int k = 0; k < window.count; ++k) {
        total += static_cast<std::uint64_t>(
            std::max(0, window.ranges[k].hi - window.ranges[k].lo + 1)
        );
    }
    return total;
}

// Compute the exact ascending disjoint index ranges in a non-decreasing
// coordinate vector where the (optionally periodic) 1D distance <= radius.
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

        // Expand if floating-point rounding in center +/- radius clipped a boundary cell.
        while (lo > 0 && inside(lo - 1)) {
            --lo;
        }
        while (hi + 1 < n && inside(hi + 1)) {
            ++hi;
        }

        // Trim edge indices that cannot satisfy the Euclidean distance test even
        // when the orthogonal displacement is zero.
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

}  // namespace


// compute_belowground_resources
// Parameters
//   xe, ye    : 1D (n_plants) arrays of plant positions
//   r_root    : 1D (n_plants) root radii
//   grid_x/y  : 2D (gy x gx) coordinate arrays for the grid
//   mesh_size : grid mesh size (retained for API compatibility)
//   n_threads : OpenMP thread count; -1 -> auto
//   periodic  : enable periodic boundary conditions (default: false)
//   lx, ly    : domain extents used when periodic is true
// Returns
//   1D (n_plants) float64 array with per-plant belowground resource factor in [0, 1]
py::array_t<double> compute_belowground_resources(
    py::array_t<double, py::array::c_style | py::array::forcecast> xe,
    py::array_t<double, py::array::c_style | py::array::forcecast> ye,
    py::array_t<double, py::array::c_style | py::array::forcecast> r_root,
    py::array_t<double, py::array::c_style | py::array::forcecast> grid_x,
    py::array_t<double, py::array::c_style | py::array::forcecast> grid_y,
    double mesh_size,
    int n_threads = -1, /* -1 -> auto */
    bool periodic = false,
    double lx = 0.0,
    double ly = 0.0
) {
    (void)mesh_size;

    // Basic input validation & grid bookkeeping
    if (ye.size() != xe.size() || r_root.size() != xe.size()) {
        throw std::invalid_argument("xe, ye, r_root must have same length");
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

    // Tolerance for checking whether a plant covers a grid cell (e^-20)
    const double allowed_error = std::exp(-20.0);

    // Raw pointers for tight loops
    const double* px = xe.data();
    const double* py_ = ye.data();
    const double* pr = r_root.data();
    const double* pgx = grid_x.data();
    const double* pgy = grid_y.data();

    // Reuse internal storage across calls. pybind11 holds the GIL here, and
    // thread-local storage isolates independent callers.
    SymmetricZOIWorkspace& workspace = get_workspace();
    std::vector<double>& x_coords = workspace.x_coords;
    std::vector<double>& y_coords = workspace.y_coords;
    std::vector<int>& cell_plant_count = workspace.cell_plant_count;
    std::vector<PlantWindow>& windows = workspace.windows;
    std::vector<std::uint64_t>& cumulative_work = workspace.cumulative_work;
    std::vector<int>& boundaries = workspace.boundaries;
    std::vector<std::vector<int>>& occupied_cells = workspace.occupied_cells;
    std::vector<std::size_t>& cell_begin = workspace.cell_begin;
    std::vector<std::size_t>& cell_end = workspace.cell_end;
    std::vector<double>& plant_counts = workspace.plant_counts;
    std::vector<double>& plant_wins = workspace.plant_wins;

    // Detect whether (grid_x, grid_y) is a non-decreasing rectilinear grid so
    // bounding-box pruning preserves the exact ascending idx traversal order.
    bool is_rectilinear = true;
    x_coords.resize(static_cast<std::size_t>(gx));
    y_coords.resize(static_cast<std::size_t>(gy));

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

    cell_plant_count.assign(static_cast<std::size_t>(grid_size), 0);
    cell_begin.resize(static_cast<std::size_t>(n_plants));
    cell_end.resize(static_cast<std::size_t>(n_plants));
    plant_counts.resize(static_cast<std::size_t>(n_plants));
    plant_wins.resize(static_cast<std::size_t>(n_plants));

    int thread_count = 1;
#ifdef _OPENMP
    // The deterministic partition assumes the requested team size is used.
    // Disabling dynamic teams does not override OMP_NUM_THREADS.
    omp_set_dynamic(0);
    thread_count = (n_threads > 0) ? n_threads : omp_get_max_threads();
    thread_count = std::max(1, std::min(thread_count, n_plants));
#else
    (void)n_threads;
#endif
    const int requested_thread_count = thread_count;

    auto set_uniform_boundaries = [&](int count) {
        boundaries.assign(static_cast<std::size_t>(count) + 1, 0);
        boundaries[count] = n_plants;
        for (int t = 1; t < count; ++t) {
            boundaries[t] = static_cast<int>(
                static_cast<std::int64_t>(n_plants) * t / count
            );
        }
    };

    auto set_work_boundaries = [&](int count) {
        boundaries.assign(static_cast<std::size_t>(count) + 1, 0);
        boundaries[count] = n_plants;
        const std::uint64_t total_work = cumulative_work[n_plants];
        if (total_work == 0) {
            set_uniform_boundaries(count);
            return;
        }

        const std::uint64_t ucount = static_cast<std::uint64_t>(count);
        const std::uint64_t q = total_work / ucount;
        const std::uint64_t r = total_work % ucount;
        for (int t = 1; t < count; ++t) {
            const std::uint64_t ut = static_cast<std::uint64_t>(t);
            const std::uint64_t target = q * ut + (r * ut) / ucount;
            boundaries[t] = static_cast<int>(
                std::lower_bound(cumulative_work.begin(), cumulative_work.end(), target)
                - cumulative_work.begin()
            );
        }
    };

    auto prepare_rectilinear_boundaries = [&]() {
        cumulative_work[0] = 0;
        for (int i = 0; i < n_plants; ++i) {
            const PlantWindow& window = windows[i];
            const std::uint64_t cols = axis_window_size(window.x);
            const std::uint64_t rows = axis_window_size(window.y);
            cumulative_work[i + 1] = cumulative_work[i] + rows * cols;
        }
        set_work_boundaries(thread_count);
    };

    if (is_rectilinear) {
        windows.resize(static_cast<std::size_t>(n_plants));
        cumulative_work.resize(static_cast<std::size_t>(n_plants) + 1);
        if (requested_thread_count < 4) {
            for (int i = 0; i < n_plants; ++i) {
                const double r_with_tol = pr[i] + allowed_error;
                windows[i] = {
                    compute_axis_window(x_coords, px[i], r_with_tol, periodic, lx),
                    compute_axis_window(y_coords, py_[i], r_with_tol, periodic, ly)
                };
            }
            prepare_rectilinear_boundaries();
        }
    } else {
        set_uniform_boundaries(thread_count);
    }

    if (occupied_cells.size() < static_cast<std::size_t>(thread_count)) {
        occupied_cells.resize(static_cast<std::size_t>(thread_count));
    }
    for (int tid = 0; tid < thread_count; ++tid) {
        occupied_cells[tid].clear();
    }

    // Keep window preprocessing, occupied-cell collection, count merge, and
    // per-plant resource accumulation in one OpenMP region.
#ifdef _OPENMP
    #pragma omp parallel num_threads(requested_thread_count)
#endif
    {
#ifdef _OPENMP
        // Record the actual team size if the runtime supplies a smaller team
        // than requested (for example when OMP_THREAD_LIMIT is set).
        #pragma omp single
        {
            const int actual_thread_count = omp_get_num_threads();
            if (actual_thread_count != thread_count) {
                thread_count = actual_thread_count;
                if (occupied_cells.size() < static_cast<std::size_t>(thread_count)) {
                    occupied_cells.resize(static_cast<std::size_t>(thread_count));
                }
                for (int t = 0; t < thread_count; ++t) {
                    occupied_cells[t].clear();
                }
                if (!is_rectilinear) {
                    set_uniform_boundaries(thread_count);
                } else if (requested_thread_count < 4) {
                    set_work_boundaries(thread_count);
                }
            }
        }
        const int tid = omp_get_thread_num();
#else
        const int tid = 0;
#endif

        if (is_rectilinear && requested_thread_count >= 4) {
#ifdef _OPENMP
            #pragma omp for schedule(static)
#endif
            for (int i = 0; i < n_plants; ++i) {
                const double r_with_tol = pr[i] + allowed_error;
                windows[i] = {
                    compute_axis_window(x_coords, px[i], r_with_tol, periodic, lx),
                    compute_axis_window(y_coords, py_[i], r_with_tol, periodic, ly)
                };
            }

#ifdef _OPENMP
            #pragma omp single
#endif
            {
                prepare_rectilinear_boundaries();
            }
        }

        // Pass 1a: collect occupied grid cells per plant in strictly ascending
        // idx order into thread-private buffers (no shared writes, no atomics).
        std::vector<int>& cells = occupied_cells[tid];
        const int plant_begin = boundaries[tid];
        const int plant_end = boundaries[tid + 1];

        if (is_rectilinear) {
            const std::uint64_t candidate_work =
                cumulative_work[plant_end] - cumulative_work[plant_begin];
            if (candidate_work <= cells.max_size()) {
                cells.reserve(static_cast<std::size_t>(candidate_work));
            }

            if (periodic) {
                for (int i = plant_begin; i < plant_end; ++i) {
                    cell_begin[i] = cells.size();

                    const double x = px[i];
                    const double y = py_[i];
                    const double r_with_tol = pr[i] + allowed_error;
                    const PlantWindow& window = windows[i];

                    for (int yr = 0; yr < window.y.count; ++yr) {
                        const int row_lo = window.y.ranges[yr].lo;
                        const int row_hi = window.y.ranges[yr].hi;
                        for (int row = row_lo; row <= row_hi; ++row) {
                            double dy = y_coords[row] - y;
                            dy -= ly * std::round(dy / ly);
                            const double dy2 = dy * dy;
                            const int row_offset = row * gx;

                            for (int xr = 0; xr < window.x.count; ++xr) {
                                const int col_lo = window.x.ranges[xr].lo;
                                const int col_hi = window.x.ranges[xr].hi;
                                for (int col = col_lo; col <= col_hi; ++col) {
                                    double dx = x_coords[col] - x;
                                    dx -= lx * std::round(dx / lx);
                                    const double dist = std::sqrt(dx * dx + dy2);
                                    if (r_with_tol >= dist) {
                                        cells.push_back(row_offset + col);
                                    }
                                }
                            }
                        }
                    }

                    cell_end[i] = cells.size();
                    plant_counts[i] = static_cast<double>(cell_end[i] - cell_begin[i]);
                }
            } else {
                for (int i = plant_begin; i < plant_end; ++i) {
                    cell_begin[i] = cells.size();

                    const double x = px[i];
                    const double y = py_[i];
                    const double r_with_tol = pr[i] + allowed_error;
                    const PlantWindow& window = windows[i];

                    if (window.y.count > 0 && window.x.count > 0) {
                        const int row_lo = window.y.ranges[0].lo;
                        const int row_hi = window.y.ranges[0].hi;
                        const int col_lo = window.x.ranges[0].lo;
                        const int col_hi = window.x.ranges[0].hi;

                        for (int row = row_lo; row <= row_hi; ++row) {
                            const double dy = y_coords[row] - y;
                            const double dy2 = dy * dy;
                            const int row_offset = row * gx;

                            for (int col = col_lo; col <= col_hi; ++col) {
                                const double dx = x_coords[col] - x;
                                const double dist = std::sqrt(dx * dx + dy2);
                                if (r_with_tol >= dist) {
                                    cells.push_back(row_offset + col);
                                }
                            }
                        }
                    }

                    cell_end[i] = cells.size();
                    plant_counts[i] = static_cast<double>(cell_end[i] - cell_begin[i]);
                }
            }
        } else {
            for (int i = plant_begin; i < plant_end; ++i) {
                cell_begin[i] = cells.size();

                const double x = px[i];
                const double y = py_[i];
                const double r_with_tol = pr[i] + allowed_error;

                for (int idx = 0; idx < grid_size; ++idx) {
                    double dx = pgx[idx] - x;
                    double dy = pgy[idx] - y;
                    if (periodic) {
                        dx -= lx * std::round(dx / lx);
                        dy -= ly * std::round(dy / ly);
                    }
                    const double dist = std::sqrt(dx * dx + dy * dy);
                    if (r_with_tol >= dist) {
                        cells.push_back(idx);
                    }
                }

                cell_end[i] = cells.size();
                plant_counts[i] = static_cast<double>(cell_end[i] - cell_begin[i]);
            }
        }

        // Pass 1b: merge exact integer cell occupancy counts in a single thread.
        // The implicit barrier at the end of omp single publishes counts to Pass 2.
#ifdef _OPENMP
        #pragma omp barrier
        #pragma omp single
#endif
        {
            for (int merge_tid = 0; merge_tid < thread_count; ++merge_tid) {
                const std::vector<int>& merge_cells = occupied_cells[merge_tid];
                for (std::size_t j = 0; j < merge_cells.size(); ++j) {
                    cell_plant_count[merge_cells[j]] += 1;
                }
            }
        }

        // Pass 2: accumulate per-plant wins in parallel. Each plant sums 1/n
        // serially in strictly ascending idx order (zero floating-point OpenMP
        // reduction; threads write to disjoint plant_wins elements).
        for (int i = plant_begin; i < plant_end; ++i) {
            double local_wins = 0.0;
            const std::size_t begin = cell_begin[i];
            const std::size_t end = cell_end[i];
            for (std::size_t j = begin; j < end; ++j) {
                const int n_sharing = cell_plant_count[cells[j]];
                if (n_sharing > 0) {
                    local_wins += 1.0 / static_cast<double>(n_sharing);
                }
            }
            plant_wins[i] = local_wins;
        }
    }

    // Normalize to get per-plant resource factor; NaN guard
    py::array_t<double> out(n_plants);
    auto o = out.mutable_unchecked<1>();

    for (int i = 0; i < n_plants; ++i) {
        const double denom = plant_counts[i];
        o(i) = (denom > 0.0)
            ? (plant_wins[i] / denom)
            : std::numeric_limits<double>::quiet_NaN();

        if (o(i) != o(i)) {
            throw std::runtime_error(
                "NaN detected in belowground_resources for plants at indices: [" +
                std::to_string(i) + "]"
            );
        }
    }

    return out;
}


// pybind11 module declaration
// Exposes the function compute_belowground_resources to Python.
PYBIND11_MODULE(symzoi, m) {
    m.doc() = "Symmetric ZOI CPP core (keeps Python API unchanged)";

    m.def(
        "compute_belowground_resources",
        &compute_belowground_resources,
        py::arg("xe"),
        py::arg("ye"),
        py::arg("r_root"),
        py::arg("grid_x"),
        py::arg("grid_y"),
        py::arg("mesh_size"),
        py::arg("n_threads") = -1,
        py::arg("periodic") = false,
        py::arg("lx") = 0.0,
        py::arg("ly") = 0.0
    );
}
