// CodePawl Anvil, AGPL-3.0-only. Android subset adapted 2026-12-20. See NOTICE.
//! Multi-threaded exact spatial grid unsigned-distance and Barill 2018 fast winding BVH kernels.

use std::cmp::Ordering;
use std::collections::BTreeMap;
use std::f64::consts::PI;
use std::panic::catch_unwind;

use crate::{vec3_add, vec3_cross, vec3_dot, vec3_norm, vec3_norm_sq, vec3_scale, vec3_sub, RustU64Buffer};

#[inline]
pub fn max_parallel_threads() -> usize {
    std::thread::available_parallelism()
        .map(|count| count.get())
        .unwrap_or(8)
        .clamp(1, 4)
}

#[inline]
pub(crate) fn point_to_aabb_dist_sq(query_point: [f64; 3], box_min: [f64; 3], box_max: [f64; 3]) -> f64 {
    let mut dist_sq = 0.0_f64;
    for axis in 0..3 {
        let coord = query_point[axis];
        if coord < box_min[axis] {
            let gap = box_min[axis] - coord;
            dist_sq += gap * gap;
        } else if coord > box_max[axis] {
            let gap = coord - box_max[axis];
            dist_sq += gap * gap;
        }
    }
    dist_sq
}

#[inline]
pub(crate) fn point_to_triangle_closest_and_dist_sq(
    query_point: [f64; 3],
    vertex_a: [f64; 3],
    vertex_b: [f64; 3],
    vertex_c: [f64; 3],
) -> ([f64; 3], f64) {
    let edge_ab = vec3_sub(vertex_b, vertex_a);
    let edge_ac = vec3_sub(vertex_c, vertex_a);
    let diff_ap = vec3_sub(query_point, vertex_a);

    let dot_ab_ap = vec3_dot(edge_ab, diff_ap);
    let dot_ac_ap = vec3_dot(edge_ac, diff_ap);
    if dot_ab_ap <= 0.0 && dot_ac_ap <= 0.0 {
        return (vertex_a, vec3_norm_sq(diff_ap));
    }

    let diff_bp = vec3_sub(query_point, vertex_b);
    let dot_ab_bp = vec3_dot(edge_ab, diff_bp);
    let dot_ac_bp = vec3_dot(edge_ac, diff_bp);
    if dot_ab_bp >= 0.0 && dot_ac_bp <= dot_ab_bp {
        return (vertex_b, vec3_norm_sq(diff_bp));
    }

    let bary_vc = dot_ab_ap * dot_ac_bp - dot_ab_bp * dot_ac_ap;
    if bary_vc <= 0.0 && dot_ab_ap >= 0.0 && dot_ab_bp <= 0.0 {
        let param_ab = dot_ab_ap / (dot_ab_ap - dot_ab_bp).max(1e-18);
        let closest = vec3_add(vertex_a, vec3_scale(edge_ab, param_ab));
        return (closest, vec3_norm_sq(vec3_sub(query_point, closest)));
    }

    let diff_cp = vec3_sub(query_point, vertex_c);
    let dot_ab_cp = vec3_dot(edge_ab, diff_cp);
    let dot_ac_cp = vec3_dot(edge_ac, diff_cp);
    if dot_ac_cp >= 0.0 && dot_ab_cp <= dot_ac_cp {
        return (vertex_c, vec3_norm_sq(diff_cp));
    }

    let bary_vb = dot_ab_cp * dot_ac_ap - dot_ab_ap * dot_ac_cp;
    if bary_vb <= 0.0 && dot_ac_ap >= 0.0 && dot_ac_cp <= 0.0 {
        let param_ac = dot_ac_ap / (dot_ac_ap - dot_ac_cp).max(1e-18);
        let closest = vec3_add(vertex_a, vec3_scale(edge_ac, param_ac));
        return (closest, vec3_norm_sq(vec3_sub(query_point, closest)));
    }

    let bary_va = dot_ab_bp * dot_ac_cp - dot_ab_cp * dot_ac_bp;
    let delta_b = dot_ac_bp - dot_ab_bp;
    let delta_c = dot_ab_cp - dot_ac_cp;
    if bary_va <= 0.0 && delta_b >= 0.0 && delta_c >= 0.0 {
        let param_bc = delta_b / (delta_b + delta_c).max(1e-18);
        let edge_bc = vec3_sub(vertex_c, vertex_b);
        let closest = vec3_add(vertex_b, vec3_scale(edge_bc, param_bc));
        return (closest, vec3_norm_sq(vec3_sub(query_point, closest)));
    }

    let inv_sum = 1.0 / (bary_va + bary_vb + bary_vc).max(1e-18);
    let weight_b = bary_vb * inv_sum;
    let weight_c = bary_vc * inv_sum;
    let closest = vec3_add(
        vertex_a,
        vec3_add(vec3_scale(edge_ab, weight_b), vec3_scale(edge_ac, weight_c)),
    );
    (closest, vec3_norm_sq(vec3_sub(query_point, closest)))
}

#[derive(Clone)]
struct TriangleDistanceRecord {
    vertex_a: [f64; 3],
    vertex_b: [f64; 3],
    vertex_c: [f64; 3],
    unit_normal: [f64; 3],
    box_min: [f64; 3],
    box_max: [f64; 3],
    is_planar: bool,
}

struct TriangleSpatialGrid {
    tri_records: Vec<TriangleDistanceRecord>,
    grid_min: [f64; 3],
    grid_max: [f64; 3],
    inv_cell_size: f64,
    dims: [usize; 3],
    cell_offsets: Vec<usize>,
    cell_tri_ids: Vec<usize>,
}

fn build_triangle_spatial_grid(
    tris_raw: &[f32],
    num_tris: usize,
    max_radius: f64,
    tri_is_planar: Option<&[u8]>,
) -> TriangleSpatialGrid {
    let mut global_min = [f64::INFINITY; 3];
    let mut global_max = [f64::NEG_INFINITY; 3];
    let mut tri_records: Vec<TriangleDistanceRecord> = Vec::with_capacity(num_tris);

    for tri_idx in 0..num_tris {
        let base = tri_idx * 9;
        let vertex_a = [tris_raw[base] as f64, tris_raw[base + 1] as f64, tris_raw[base + 2] as f64];
        let vertex_b = [tris_raw[base + 3] as f64, tris_raw[base + 4] as f64, tris_raw[base + 5] as f64];
        let vertex_c = [tris_raw[base + 6] as f64, tris_raw[base + 7] as f64, tris_raw[base + 8] as f64];
        let cross_vec = vec3_cross(vec3_sub(vertex_b, vertex_a), vec3_sub(vertex_c, vertex_a));
        let cross_len = vec3_norm(cross_vec);
        let unit_normal = if cross_len > 1e-12 {
            vec3_scale(cross_vec, 1.0 / cross_len)
        } else {
            [0.0, 0.0, 0.0]
        };
        let box_min = [
            vertex_a[0].min(vertex_b[0]).min(vertex_c[0]),
            vertex_a[1].min(vertex_b[1]).min(vertex_c[1]),
            vertex_a[2].min(vertex_b[2]).min(vertex_c[2]),
        ];
        let box_max = [
            vertex_a[0].max(vertex_b[0]).max(vertex_c[0]),
            vertex_a[1].max(vertex_b[1]).max(vertex_c[1]),
            vertex_a[2].max(vertex_b[2]).max(vertex_c[2]),
        ];
        for axis in 0..3 {
            global_min[axis] = global_min[axis].min(box_min[axis]);
            global_max[axis] = global_max[axis].max(box_max[axis]);
        }
        let is_planar = tri_is_planar.map_or(true, |flags| flags[tri_idx] != 0);
        tri_records.push(TriangleDistanceRecord {
            vertex_a,
            vertex_b,
            vertex_c,
            unit_normal,
            box_min,
            box_max,
            is_planar,
        });
    }

    let extent_x = (global_max[0] - global_min[0]).max(1e-6);
    let extent_y = (global_max[1] - global_min[1]).max(1e-6);
    let extent_z = (global_max[2] - global_min[2]).max(1e-6);
    let max_extent = extent_x.max(extent_y).max(extent_z);
    let cell_size = max_radius.max(max_extent / 64.0).max(1e-6);
    let inv_cell_size = 1.0 / cell_size;

    let grid_min = [
        global_min[0] - max_radius,
        global_min[1] - max_radius,
        global_min[2] - max_radius,
    ];
    let grid_max = [
        global_max[0] + max_radius,
        global_max[1] + max_radius,
        global_max[2] + max_radius,
    ];
    let dim_x = (((grid_max[0] - grid_min[0]) * inv_cell_size).ceil() as usize + 1).clamp(1, 72);
    let dim_y = (((grid_max[1] - grid_min[1]) * inv_cell_size).ceil() as usize + 1).clamp(1, 72);
    let dim_z = (((grid_max[2] - grid_min[2]) * inv_cell_size).ceil() as usize + 1).clamp(1, 72);
    let total_cells = dim_x * dim_y * dim_z;

    let mut cell_counts = vec![0usize; total_cells];
    let mut tri_cell_bounds: Vec<[usize; 6]> = Vec::with_capacity(num_tris);
    for record in &tri_records {
        let min_cell_x = (((record.box_min[0] - grid_min[0]) * inv_cell_size).floor() as isize).clamp(0, dim_x as isize - 1) as usize;
        let max_cell_x = (((record.box_max[0] - grid_min[0]) * inv_cell_size).floor() as isize).clamp(0, dim_x as isize - 1) as usize;
        let min_cell_y = (((record.box_min[1] - grid_min[1]) * inv_cell_size).floor() as isize).clamp(0, dim_y as isize - 1) as usize;
        let max_cell_y = (((record.box_max[1] - grid_min[1]) * inv_cell_size).floor() as isize).clamp(0, dim_y as isize - 1) as usize;
        let min_cell_z = (((record.box_min[2] - grid_min[2]) * inv_cell_size).floor() as isize).clamp(0, dim_z as isize - 1) as usize;
        let max_cell_z = (((record.box_max[2] - grid_min[2]) * inv_cell_size).floor() as isize).clamp(0, dim_z as isize - 1) as usize;
        tri_cell_bounds.push([min_cell_x, max_cell_x, min_cell_y, max_cell_y, min_cell_z, max_cell_z]);
        for cell_x in min_cell_x..=max_cell_x {
            let slice_x = cell_x * dim_y * dim_z;
            for cell_y in min_cell_y..=max_cell_y {
                let slice_xy = slice_x + cell_y * dim_z;
                for cell_z in min_cell_z..=max_cell_z {
                    cell_counts[slice_xy + cell_z] += 1;
                }
            }
        }
    }

    let mut cell_offsets = vec![0usize; total_cells + 1];
    for cell_idx in 0..total_cells {
        cell_offsets[cell_idx + 1] = cell_offsets[cell_idx] + cell_counts[cell_idx];
    }
    let mut cell_fill_cursor = cell_offsets[..total_cells].to_vec();
    let mut cell_tri_ids = vec![0usize; cell_offsets[total_cells]];
    for (tri_idx, bounds) in tri_cell_bounds.iter().enumerate() {
        for cell_x in bounds[0]..=bounds[1] {
            let slice_x = cell_x * dim_y * dim_z;
            for cell_y in bounds[2]..=bounds[3] {
                let slice_xy = slice_x + cell_y * dim_z;
                for cell_z in bounds[4]..=bounds[5] {
                    let cell_flat = slice_xy + cell_z;
                    let write_pos = cell_fill_cursor[cell_flat];
                    cell_tri_ids[write_pos] = tri_idx;
                    cell_fill_cursor[cell_flat] = write_pos + 1;
                }
            }
        }
    }

    TriangleSpatialGrid {
        tri_records,
        grid_min,
        grid_max,
        inv_cell_size,
        dims: [dim_x, dim_y, dim_z],
        cell_offsets,
        cell_tri_ids,
    }
}

#[inline]
fn query_closest_triangle_in_grid(
    grid: &TriangleSpatialGrid,
    query_point: [f64; 3],
    max_radius: f64,
    fallback_dist: f64,
    use_prism_metric: bool,
) -> ([f64; 3], [f64; 3], f64, bool) {
    if query_point[0] < grid.grid_min[0]
        || query_point[0] > grid.grid_max[0]
        || query_point[1] < grid.grid_min[1]
        || query_point[1] > grid.grid_max[1]
        || query_point[2] < grid.grid_min[2]
        || query_point[2] > grid.grid_max[2]
    {
        return (query_point, [0.0, 0.0, 0.0], fallback_dist, false);
    }

    let [dim_x, dim_y, dim_z] = grid.dims;
    let center_x = (((query_point[0] - grid.grid_min[0]) * grid.inv_cell_size).floor() as isize)
        .clamp(0, dim_x as isize - 1);
    let center_y = (((query_point[1] - grid.grid_min[1]) * grid.inv_cell_size).floor() as isize)
        .clamp(0, dim_y as isize - 1);
    let center_z = (((query_point[2] - grid.grid_min[2]) * grid.inv_cell_size).floor() as isize)
        .clamp(0, dim_z as isize - 1);

    let low_x = (center_x - 1).max(0) as usize;
    let high_x = (center_x + 1).min(dim_x as isize - 1) as usize;
    let low_y = (center_y - 1).max(0) as usize;
    let high_y = (center_y + 1).min(dim_y as isize - 1) as usize;
    let low_z = (center_z - 1).max(0) as usize;
    let high_z = (center_z + 1).min(dim_z as isize - 1) as usize;

    let mut best_metric_sq = max_radius * max_radius;
    let mut best_l2_sq = if use_prism_metric {
        2.0 * best_metric_sq
    } else {
        best_metric_sq
    };
    let mut best_perp_sq = -1.0_f64;
    let mut best_point = query_point;
    let mut best_normal = [0.0, 0.0, 0.0];
    let mut best_is_planar = false;
    let mut found_within = false;

    for cell_x in low_x..=high_x {
        let slice_x = cell_x * dim_y * dim_z;
        for cell_y in low_y..=high_y {
            let slice_xy = slice_x + cell_y * dim_z;
            for cell_z in low_z..=high_z {
                let cell_flat = slice_xy + cell_z;
                let start_pos = grid.cell_offsets[cell_flat];
                let end_pos = grid.cell_offsets[cell_flat + 1];
                for &tri_idx in &grid.cell_tri_ids[start_pos..end_pos] {
                    let record = &grid.tri_records[tri_idx];
                    let max_l2_sq_bound = if use_prism_metric {
                        2.0 * best_metric_sq
                    } else {
                        best_metric_sq
                    };
                    if point_to_aabb_dist_sq(query_point, record.box_min, record.box_max)
                        > max_l2_sq_bound
                    {
                        continue;
                    }
                    let (cand_pt, cand_l2_sq) = point_to_triangle_closest_and_dist_sq(
                        query_point,
                        record.vertex_a,
                        record.vertex_b,
                        record.vertex_c,
                    );
                    if cand_l2_sq > max_l2_sq_bound {
                        continue;
                    }
                    let (cand_metric_sq, cand_perp_sq) =
                        if use_prism_metric && record.is_planar && vec3_norm_sq(record.unit_normal) > 0.25 {
                            let diff = vec3_sub(query_point, cand_pt);
                            let signed_perp = vec3_dot(diff, record.unit_normal);
                            let perp_sq = signed_perp * signed_perp;
                            let par_sq = (cand_l2_sq - perp_sq).max(0.0);
                            (perp_sq.max(par_sq), perp_sq)
                        } else {
                            (cand_l2_sq, cand_l2_sq)
                        };
                    let accept = if !use_prism_metric {
                        cand_metric_sq <= best_metric_sq
                    } else if cand_metric_sq < best_metric_sq - 1e-12 {
                        true
                    } else if (cand_metric_sq - best_metric_sq).abs() <= 1e-12 {
                        if cand_l2_sq < best_l2_sq - 1e-12 {
                            true
                        } else if (cand_l2_sq - best_l2_sq).abs() <= 1e-12 {
                            !found_within || (cand_perp_sq > best_perp_sq + 1e-12)
                        } else {
                            false
                        }
                    } else {
                        false
                    };
                    if accept {
                        best_metric_sq = cand_metric_sq;
                        best_l2_sq = cand_l2_sq;
                        best_perp_sq = cand_perp_sq;
                        best_point = cand_pt;
                        best_normal = record.unit_normal;
                        best_is_planar = record.is_planar;
                        found_within = true;
                    }
                }
            }
        }
    }

    if found_within {
        (best_point, best_normal, best_metric_sq.max(0.0).sqrt(), best_is_planar)
    } else {
        (query_point, [0.0, 0.0, 0.0], fallback_dist, false)
    }
}

/// Exact uniform-grid-binned multi-threaded Euclidean unsigned distance within `max_radius`.
/// Points farther than `max_radius` (or outside the padded bounding box) receive `max_radius + 1.0`.
#[no_mangle]
pub unsafe extern "C" fn rust_unsigned_distance_within_radius(
    queries_ptr: *const f32,
    num_queries: usize,
    tri_verts_ptr: *const f32,
    num_tris: usize,
    max_radius: f64,
    out_dists: *mut RustU64Buffer,
) -> i32 {
    let result = catch_unwind(|| {
        if out_dists.is_null() {
            return -1;
        }
        if num_queries == 0 {
            *out_dists = RustU64Buffer::empty();
            return 0;
        }
        let queries_raw = std::slice::from_raw_parts(queries_ptr, num_queries * 3);
        let fallback_dist = max_radius + 1.0;
        if num_tris == 0 || !max_radius.is_finite() || max_radius <= 0.0 {
            let fallback = vec![fallback_dist; num_queries];
            *out_dists = RustU64Buffer::from_f64_slice(&fallback);
            return 0;
        }
        let tris_raw = std::slice::from_raw_parts(tri_verts_ptr, num_tris * 9);
        let spatial_grid = build_triangle_spatial_grid(tris_raw, num_tris, max_radius, None);
        let grid_ref = &spatial_grid;

        let mut distances = vec![fallback_dist; num_queries];
        let thread_count = if num_queries >= 4096 { max_parallel_threads() } else { 1 };
        let chunk_size = (num_queries + thread_count - 1) / thread_count;

        std::thread::scope(|scope| {
            for (chunk_idx, out_chunk) in distances.chunks_mut(chunk_size).enumerate() {
                let query_offset = chunk_idx * chunk_size;
                scope.spawn(move || {
                    for (local_idx, dist_slot) in out_chunk.iter_mut().enumerate() {
                        let base = (query_offset + local_idx) * 3;
                        let query_point = [
                            queries_raw[base] as f64,
                            queries_raw[base + 1] as f64,
                            queries_raw[base + 2] as f64,
                        ];
                        let (_, _, dist_val, _) =
                            query_closest_triangle_in_grid(grid_ref, query_point, max_radius, fallback_dist, false);
                        *dist_slot = dist_val;
                    }
                });
            }
        });

        *out_dists = RustU64Buffer::from_f64_slice(&distances);
        0
    });
    result.unwrap_or(-1)
}

/// Exact uniform-grid-binned multi-threaded closest triangle point, unit normal, and distance within `max_radius`.
#[no_mangle]
pub unsafe extern "C" fn rust_closest_point_on_triangles_within_radius(
    queries_ptr: *const f32,
    num_queries: usize,
    tri_verts_ptr: *const f32,
    num_tris: usize,
    max_radius: f64,
    out_closest_pts: *mut RustU64Buffer,
    out_tri_normals: *mut RustU64Buffer,
    out_dists: *mut RustU64Buffer,
) -> i32 {
    let result = catch_unwind(|| {
        if out_closest_pts.is_null() || out_tri_normals.is_null() || out_dists.is_null() {
            return -1;
        }
        if num_queries == 0 {
            *out_closest_pts = RustU64Buffer::empty();
            *out_tri_normals = RustU64Buffer::empty();
            *out_dists = RustU64Buffer::empty();
            return 0;
        }
        let queries_raw = std::slice::from_raw_parts(queries_ptr, num_queries * 3);
        let fallback_dist = max_radius + 1.0;
        let mut closest_flat: Vec<f64> = Vec::with_capacity(num_queries * 3);
        for val_idx in 0..(num_queries * 3) {
            closest_flat.push(queries_raw[val_idx] as f64);
        }
        let mut normals_flat = vec![0.0_f64; num_queries * 3];
        let mut distances = vec![fallback_dist; num_queries];

        if num_tris == 0 || !max_radius.is_finite() || max_radius <= 0.0 {
            *out_closest_pts = RustU64Buffer::from_f64_slice(&closest_flat);
            *out_tri_normals = RustU64Buffer::from_f64_slice(&normals_flat);
            *out_dists = RustU64Buffer::from_f64_slice(&distances);
            return 0;
        }

        let tris_raw = std::slice::from_raw_parts(tri_verts_ptr, num_tris * 9);
        let spatial_grid = build_triangle_spatial_grid(tris_raw, num_tris, max_radius, None);
        let grid_ref = &spatial_grid;

        let thread_count = if num_queries >= 4096 { max_parallel_threads() } else { 1 };
        let chunk_size = (num_queries + thread_count - 1) / thread_count;

        std::thread::scope(|scope| {
            for (chunk_idx, ((pts_chunk, norms_chunk), dists_chunk)) in closest_flat
                .chunks_mut(chunk_size * 3)
                .zip(normals_flat.chunks_mut(chunk_size * 3))
                .zip(distances.chunks_mut(chunk_size))
                .enumerate()
            {
                let query_offset = chunk_idx * chunk_size;
                scope.spawn(move || {
                    for (local_idx, dist_slot) in dists_chunk.iter_mut().enumerate() {
                        let base = (query_offset + local_idx) * 3;
                        let query_point = [
                            queries_raw[base] as f64,
                            queries_raw[base + 1] as f64,
                            queries_raw[base + 2] as f64,
                        ];
                        let (closest_pt, tri_norm, dist_val, _) =
                            query_closest_triangle_in_grid(grid_ref, query_point, max_radius, fallback_dist, false);
                        let out_base = local_idx * 3;
                        pts_chunk[out_base] = closest_pt[0];
                        pts_chunk[out_base + 1] = closest_pt[1];
                        pts_chunk[out_base + 2] = closest_pt[2];
                        norms_chunk[out_base] = tri_norm[0];
                        norms_chunk[out_base + 1] = tri_norm[1];
                        norms_chunk[out_base + 2] = tri_norm[2];
                        *dist_slot = dist_val;
                    }
                });
            }
        });

        *out_closest_pts = RustU64Buffer::from_f64_slice(&closest_flat);
        *out_tri_normals = RustU64Buffer::from_f64_slice(&normals_flat);
        *out_dists = RustU64Buffer::from_f64_slice(&distances);
        0
    });
    result.unwrap_or(-1)
}

/// Exact uniform-grid-binned multi-threaded hybrid Chebyshev prism / Euclidean distance within `max_radius`.
/// Planar CAD triangles use sharp prism metric max(d_perp, d_par); curved triangles use smooth L2 distance.
#[no_mangle]
pub unsafe extern "C" fn rust_prism_distance_within_radius(
    queries_ptr: *const f32,
    num_queries: usize,
    tri_verts_ptr: *const f32,
    num_tris: usize,
    tri_is_planar_ptr: *const u8,
    max_radius: f64,
    out_dists: *mut RustU64Buffer,
) -> i32 {
    let result = catch_unwind(|| {
        if out_dists.is_null() {
            return -1;
        }
        if num_queries == 0 {
            *out_dists = RustU64Buffer::empty();
            return 0;
        }
        let queries_raw = std::slice::from_raw_parts(queries_ptr, num_queries * 3);
        let fallback_dist = max_radius + 1.0;
        if num_tris == 0 || !max_radius.is_finite() || max_radius <= 0.0 {
            let fallback = vec![fallback_dist; num_queries];
            *out_dists = RustU64Buffer::from_f64_slice(&fallback);
            return 0;
        }
        let tris_raw = std::slice::from_raw_parts(tri_verts_ptr, num_tris * 9);
        let tri_is_planar_opt = if tri_is_planar_ptr.is_null() {
            None
        } else {
            Some(std::slice::from_raw_parts(tri_is_planar_ptr, num_tris))
        };
        let grid_radius = max_radius * 1.414214;
        let spatial_grid = build_triangle_spatial_grid(tris_raw, num_tris, grid_radius, tri_is_planar_opt);
        let grid_ref = &spatial_grid;

        let mut distances = vec![fallback_dist; num_queries];
        let thread_count = if num_queries >= 4096 { max_parallel_threads() } else { 1 };
        let chunk_size = (num_queries + thread_count - 1) / thread_count;

        std::thread::scope(|scope| {
            for (chunk_idx, out_chunk) in distances.chunks_mut(chunk_size).enumerate() {
                let query_offset = chunk_idx * chunk_size;
                scope.spawn(move || {
                    for (local_idx, dist_slot) in out_chunk.iter_mut().enumerate() {
                        let base = (query_offset + local_idx) * 3;
                        let query_point = [
                            queries_raw[base] as f64,
                            queries_raw[base + 1] as f64,
                            queries_raw[base + 2] as f64,
                        ];
                        let (_, _, dist_val, _) = query_closest_triangle_in_grid(
                            grid_ref,
                            query_point,
                            max_radius,
                            fallback_dist,
                            true,
                        );
                        *dist_slot = dist_val;
                    }
                });
            }
        });

        *out_dists = RustU64Buffer::from_f64_slice(&distances);
        0
    });
    result.unwrap_or(-1)
}

/// Exact uniform-grid-binned multi-threaded closest triangle point, unit normal, hybrid metric distance, and planar hit flag.
#[no_mangle]
pub unsafe extern "C" fn rust_closest_point_prism_within_radius(
    queries_ptr: *const f32,
    num_queries: usize,
    tri_verts_ptr: *const f32,
    num_tris: usize,
    tri_is_planar_ptr: *const u8,
    max_radius: f64,
    out_closest_pts: *mut RustU64Buffer,
    out_tri_normals: *mut RustU64Buffer,
    out_dists: *mut RustU64Buffer,
    out_is_planar: *mut RustU64Buffer,
) -> i32 {
    let result = catch_unwind(|| {
        if out_closest_pts.is_null()
            || out_tri_normals.is_null()
            || out_dists.is_null()
            || out_is_planar.is_null()
        {
            return -1;
        }
        if num_queries == 0 {
            *out_closest_pts = RustU64Buffer::empty();
            *out_tri_normals = RustU64Buffer::empty();
            *out_dists = RustU64Buffer::empty();
            *out_is_planar = RustU64Buffer::empty();
            return 0;
        }
        let queries_raw = std::slice::from_raw_parts(queries_ptr, num_queries * 3);
        let fallback_dist = max_radius + 1.0;
        let mut closest_flat: Vec<f64> = Vec::with_capacity(num_queries * 3);
        for val_idx in 0..(num_queries * 3) {
            closest_flat.push(queries_raw[val_idx] as f64);
        }
        let mut normals_flat = vec![0.0_f64; num_queries * 3];
        let mut distances = vec![fallback_dist; num_queries];
        let mut is_planar_flags = vec![0_i64; num_queries];

        if num_tris == 0 || !max_radius.is_finite() || max_radius <= 0.0 {
            *out_closest_pts = RustU64Buffer::from_f64_slice(&closest_flat);
            *out_tri_normals = RustU64Buffer::from_f64_slice(&normals_flat);
            *out_dists = RustU64Buffer::from_f64_slice(&distances);
            *out_is_planar = RustU64Buffer::from_i64_slice(&is_planar_flags);
            return 0;
        }

        let tris_raw = std::slice::from_raw_parts(tri_verts_ptr, num_tris * 9);
        let tri_is_planar_opt = if tri_is_planar_ptr.is_null() {
            None
        } else {
            Some(std::slice::from_raw_parts(tri_is_planar_ptr, num_tris))
        };
        let grid_radius = max_radius * 1.414214;
        let spatial_grid = build_triangle_spatial_grid(tris_raw, num_tris, grid_radius, tri_is_planar_opt);
        let grid_ref = &spatial_grid;

        let thread_count = if num_queries >= 4096 { max_parallel_threads() } else { 1 };
        let chunk_size = (num_queries + thread_count - 1) / thread_count;

        std::thread::scope(|scope| {
            for (chunk_idx, (((pts_chunk, norms_chunk), dists_chunk), planar_chunk)) in closest_flat
                .chunks_mut(chunk_size * 3)
                .zip(normals_flat.chunks_mut(chunk_size * 3))
                .zip(distances.chunks_mut(chunk_size))
                .zip(is_planar_flags.chunks_mut(chunk_size))
                .enumerate()
            {
                let query_offset = chunk_idx * chunk_size;
                scope.spawn(move || {
                    for (local_idx, (dist_slot, planar_slot)) in
                        dists_chunk.iter_mut().zip(planar_chunk.iter_mut()).enumerate()
                    {
                        let base = (query_offset + local_idx) * 3;
                        let query_point = [
                            queries_raw[base] as f64,
                            queries_raw[base + 1] as f64,
                            queries_raw[base + 2] as f64,
                        ];
                        let (closest_pt, tri_norm, dist_val, hit_planar) =
                            query_closest_triangle_in_grid(
                                grid_ref,
                                query_point,
                                max_radius,
                                fallback_dist,
                                true,
                            );
                        let out_base = local_idx * 3;
                        pts_chunk[out_base] = closest_pt[0];
                        pts_chunk[out_base + 1] = closest_pt[1];
                        pts_chunk[out_base + 2] = closest_pt[2];
                        norms_chunk[out_base] = tri_norm[0];
                        norms_chunk[out_base + 1] = tri_norm[1];
                        norms_chunk[out_base + 2] = tri_norm[2];
                        *dist_slot = dist_val;
                        *planar_slot = if hit_planar { 1 } else { 0 };
                    }
                });
            }
        });

        *out_closest_pts = RustU64Buffer::from_f64_slice(&closest_flat);
        *out_tri_normals = RustU64Buffer::from_f64_slice(&normals_flat);
        *out_dists = RustU64Buffer::from_f64_slice(&distances);
        *out_is_planar = RustU64Buffer::from_i64_slice(&is_planar_flags);
        0
    });
    result.unwrap_or(-1)
}

#[derive(Clone)]
struct WindingTriangleRecord {
    vertex_a: [f64; 3],
    vertex_b: [f64; 3],
    vertex_c: [f64; 3],
    centroid: [f64; 3],
    area_normal: [f64; 3],
    area: f64,
}

#[derive(Clone)]
struct WindingBvhNode {
    center: [f64; 3],
    radius_sq: f64,
    dipole: [f64; 3],
    quadrupole: [f64; 9],
    quad_trace: f64,
    left_or_start: usize,
    right_or_count: usize,
    is_leaf: bool,
}

fn build_winding_bvh_node(
    tri_records: &mut [WindingTriangleRecord],
    tri_start: usize,
    tri_end: usize,
    nodes: &mut Vec<WindingBvhNode>,
) -> usize {
    let count = tri_end - tri_start;
    let mut weight_sum = 0.0_f64;
    let mut weighted_center = [0.0_f64; 3];
    let mut geom_center = [0.0_f64; 3];
    let mut dipole = [0.0_f64; 3];
    let mut c_min = [f64::INFINITY; 3];
    let mut c_max = [f64::NEG_INFINITY; 3];

    for record in &tri_records[tri_start..tri_end] {
        weight_sum += record.area;
        for axis in 0..3 {
            weighted_center[axis] += record.centroid[axis] * record.area;
            geom_center[axis] += record.centroid[axis];
            dipole[axis] += record.area_normal[axis];
            c_min[axis] = c_min[axis].min(record.centroid[axis]);
            c_max[axis] = c_max[axis].max(record.centroid[axis]);
        }
    }

    let center = if weight_sum > 1e-18 {
        vec3_scale(weighted_center, 1.0 / weight_sum)
    } else {
        vec3_scale(geom_center, 1.0 / (count.max(1) as f64))
    };

    let mut radius_sq = 0.0_f64;
    let mut quadrupole = [0.0_f64; 9];
    for record in &tri_records[tri_start..tri_end] {
        radius_sq = radius_sq
            .max(vec3_norm_sq(vec3_sub(record.vertex_a, center)))
            .max(vec3_norm_sq(vec3_sub(record.vertex_b, center)))
            .max(vec3_norm_sq(vec3_sub(record.vertex_c, center)));
        let offset = vec3_sub(record.centroid, center);
        for row_idx in 0..3 {
            let area_norm_row = record.area_normal[row_idx];
            for col_idx in 0..3 {
                quadrupole[row_idx * 3 + col_idx] += area_norm_row * offset[col_idx];
            }
        }
    }
    let quad_trace = quadrupole[0] + quadrupole[4] + quadrupole[8];

    let node_index = nodes.len();
    let span_x = c_max[0] - c_min[0];
    let span_y = c_max[1] - c_min[1];
    let span_z = c_max[2] - c_min[2];
    let max_span = span_x.max(span_y).max(span_z);

    if count <= 16 || max_span <= 1e-12 {
        nodes.push(WindingBvhNode {
            center,
            radius_sq,
            dipole,
            quadrupole,
            quad_trace,
            left_or_start: tri_start,
            right_or_count: count,
            is_leaf: true,
        });
        return node_index;
    }

    let split_axis = if span_x >= span_y && span_x >= span_z {
        0usize
    } else if span_y >= span_z {
        1usize
    } else {
        2usize
    };
    let mid_offset = count / 2;
    tri_records[tri_start..tri_end]
        .select_nth_unstable_by(mid_offset, |left_rec, right_rec| {
            left_rec.centroid[split_axis]
                .partial_cmp(&right_rec.centroid[split_axis])
                .unwrap_or(Ordering::Equal)
        });
    let split_index = tri_start + mid_offset;

    nodes.push(WindingBvhNode {
        center,
        radius_sq,
        dipole,
        quadrupole,
        quad_trace,
        left_or_start: 0,
        right_or_count: 0,
        is_leaf: false,
    });

    let left_child = build_winding_bvh_node(tri_records, tri_start, split_index, nodes);
    let right_child = build_winding_bvh_node(tri_records, split_index, tri_end, nodes);
    nodes[node_index].left_or_start = left_child;
    nodes[node_index].right_or_count = right_child;
    node_index
}

/// Multi-threaded Barill et al. 2018 Fast Winding Numbers over a binary BVH with exact solid-angle leaves.
#[no_mangle]
pub unsafe extern "C" fn rust_fast_winding_numbers(
    queries_ptr: *const f32,
    num_queries: usize,
    tri_verts_ptr: *const f32,
    num_tris: usize,
    beta: f64,
    out_winding: *mut RustU64Buffer,
) -> i32 {
    let result = catch_unwind(|| {
        if out_winding.is_null() {
            return -1;
        }
        if num_queries == 0 {
            *out_winding = RustU64Buffer::empty();
            return 0;
        }
        if num_tris == 0 {
            let zeros = vec![0.0_f64; num_queries];
            *out_winding = RustU64Buffer::from_f64_slice(&zeros);
            return 0;
        }
        let queries_raw = std::slice::from_raw_parts(queries_ptr, num_queries * 3);
        let tris_raw = std::slice::from_raw_parts(tri_verts_ptr, num_tris * 9);

        let mut tri_records: Vec<WindingTriangleRecord> = Vec::with_capacity(num_tris);
        for tri_idx in 0..num_tris {
            let base = tri_idx * 9;
            let vertex_a = [tris_raw[base] as f64, tris_raw[base + 1] as f64, tris_raw[base + 2] as f64];
            let vertex_b = [tris_raw[base + 3] as f64, tris_raw[base + 4] as f64, tris_raw[base + 5] as f64];
            let vertex_c = [tris_raw[base + 6] as f64, tris_raw[base + 7] as f64, tris_raw[base + 8] as f64];
            let centroid = [
                (vertex_a[0] + vertex_b[0] + vertex_c[0]) / 3.0,
                (vertex_a[1] + vertex_b[1] + vertex_c[1]) / 3.0,
                (vertex_a[2] + vertex_b[2] + vertex_c[2]) / 3.0,
            ];
            let edge_ab = vec3_sub(vertex_b, vertex_a);
            let edge_ac = vec3_sub(vertex_c, vertex_a);
            let area_normal = vec3_scale(vec3_cross(edge_ab, edge_ac), 0.5);
            let area = vec3_norm(area_normal).max(1e-12);
            tri_records.push(WindingTriangleRecord {
                vertex_a,
                vertex_b,
                vertex_c,
                centroid,
                area_normal,
                area,
            });
        }

        let mut bvh_nodes: Vec<WindingBvhNode> = Vec::with_capacity((num_tris / 6).max(64));
        build_winding_bvh_node(&mut tri_records, 0, num_tris, &mut bvh_nodes);

        let beta_sq = beta.max(1.5) * beta.max(1.5);
        let four_pi_inv = 1.0 / (4.0 * PI);
        let mut winding_values = vec![0.0_f64; num_queries];
        let thread_count = if num_queries >= 2048 { max_parallel_threads() } else { 1 };
        let chunk_size = (num_queries + thread_count - 1) / thread_count;

        std::thread::scope(|scope| {
            for (chunk_idx, out_chunk) in winding_values.chunks_mut(chunk_size).enumerate() {
                let query_offset = chunk_idx * chunk_size;
                let records_ref = &tri_records;
                let nodes_ref = &bvh_nodes;
                scope.spawn(move || {
                    let mut stack = [0usize; 64];
                    for (local_idx, winding_slot) in out_chunk.iter_mut().enumerate() {
                        let q_idx = query_offset + local_idx;
                        let base = q_idx * 3;
                        let query_point = [
                            queries_raw[base] as f64,
                            queries_raw[base + 1] as f64,
                            queries_raw[base + 2] as f64,
                        ];

                        let mut solid_sum = 0.0_f64;
                        let mut stack_top = 1usize;
                        stack[0] = 0usize;

                        while stack_top > 0 {
                            stack_top -= 1;
                            let node = &nodes_ref[stack[stack_top]];
                            let delta = vec3_sub(node.center, query_point);
                            let dist_sq = vec3_norm_sq(delta);

                            if !node.is_leaf && dist_sq > beta_sq * node.radius_sq {
                                let safe_dist_sq = dist_sq.max(1e-12);
                                let inv_dist = 1.0 / safe_dist_sq.sqrt();
                                let inv_dist_3 = inv_dist / safe_dist_sq;
                                let inv_dist_5 = inv_dist_3 / safe_dist_sq;

                                let dipole_term = vec3_dot(delta, node.dipole) * inv_dist_3;
                                let quad_row_0 = node.quadrupole[0] * delta[0]
                                    + node.quadrupole[1] * delta[1]
                                    + node.quadrupole[2] * delta[2];
                                let quad_row_1 = node.quadrupole[3] * delta[0]
                                    + node.quadrupole[4] * delta[1]
                                    + node.quadrupole[5] * delta[2];
                                let quad_row_2 = node.quadrupole[6] * delta[0]
                                    + node.quadrupole[7] * delta[1]
                                    + node.quadrupole[8] * delta[2];
                                let quad_bilinear = delta[0] * quad_row_0 + delta[1] * quad_row_1 + delta[2] * quad_row_2;
                                let quad_term = node.quad_trace * inv_dist_3 - 3.0 * quad_bilinear * inv_dist_5;
                                solid_sum += dipole_term + quad_term;
                            } else if node.is_leaf {
                                let tri_start = node.left_or_start;
                                let tri_end = tri_start + node.right_or_count;
                                for record in &records_ref[tri_start..tri_end] {
                                    let vec_a = vec3_sub(record.vertex_a, query_point);
                                    let vec_b = vec3_sub(record.vertex_b, query_point);
                                    let vec_c = vec3_sub(record.vertex_c, query_point);

                                    let len_a = vec3_norm(vec_a).max(1e-12);
                                    let len_b = vec3_norm(vec_b).max(1e-12);
                                    let len_c = vec3_norm(vec_c).max(1e-12);

                                    let determinant = vec3_dot(vec_a, vec3_cross(vec_b, vec_c));
                                    let dot_ab = vec3_dot(vec_a, vec_b);
                                    let dot_bc = vec3_dot(vec_b, vec_c);
                                    let dot_ca = vec3_dot(vec_c, vec_a);
                                    let denominator =
                                        len_a * len_b * len_c + dot_ab * len_c + dot_bc * len_a + dot_ca * len_b;
                                    solid_sum += 2.0 * determinant.atan2(denominator);
                                }
                            } else if stack_top + 2 <= stack.len() {
                                stack[stack_top] = node.left_or_start;
                                stack[stack_top + 1] = node.right_or_count;
                                stack_top += 2;
                            }
                        }

                        *winding_slot = solid_sum * four_pi_inv;
                    }
                });
            }
        });

        *out_winding = RustU64Buffer::from_f64_slice(&winding_values);
        0
    });
    result.unwrap_or(-1)
}

/// Parallel deterministic RIMLS (Oztireli 2009) smooth implicit surface projection on smooth vertices.
#[no_mangle]
pub unsafe extern "C" fn rust_rimls_project_vertices(
    query_pts_ptr: *const f64,
    query_norms_ptr: *const f64,
    query_mask_ptr: *const u8,
    num_queries: usize,
    ref_pts_ptr: *const f64,
    ref_norms_ptr: *const f64,
    ref_areas_ptr: *const f64,
    num_refs: usize,
    bandwidth_h: f64,
    sigma_normal: f64,
    sigma_residual: f64,
    max_shift: f64,
    num_iters: usize,
    out_points: *mut RustU64Buffer,
) -> i32 {
    if out_points.is_null() {
        return -1;
    }
    *out_points = RustU64Buffer::empty();
    let kernel_result = catch_unwind(|| {
        if num_queries == 0 {
            *out_points = RustU64Buffer::empty();
            return 0;
        }
        if query_pts_ptr.is_null() || query_norms_ptr.is_null() || query_mask_ptr.is_null() {
            return -1;
        }
        let query_pts = std::slice::from_raw_parts(query_pts_ptr, num_queries * 3);
        let query_norms = std::slice::from_raw_parts(query_norms_ptr, num_queries * 3);
        let query_mask = std::slice::from_raw_parts(query_mask_ptr, num_queries);

        let mut projected_flat = query_pts.to_vec();
        if num_refs == 0 || ref_pts_ptr.is_null() || ref_norms_ptr.is_null() || ref_areas_ptr.is_null() {
            *out_points = RustU64Buffer::from_f64_slice(&projected_flat);
            return 0;
        }
        let ref_pts = std::slice::from_raw_parts(ref_pts_ptr, num_refs * 3);
        let ref_norms = std::slice::from_raw_parts(ref_norms_ptr, num_refs * 3);
        let ref_areas = std::slice::from_raw_parts(ref_areas_ptr, num_refs);

        let safe_bandwidth = bandwidth_h.max(1e-9);
        let inv_bandwidth_sq = 1.0 / (safe_bandwidth * safe_bandwidth);
        let safe_sigma_n_sq = (sigma_normal.max(1e-4)) * (sigma_normal.max(1e-4));
        let safe_sigma_r_sq = (sigma_residual.max(1e-9)) * (sigma_residual.max(1e-9));
        let safe_max_shift = max_shift.max(0.0);
        let step_clamp = 0.5 * safe_max_shift;
        let iters = num_iters.clamp(1, 12);

        let mut spatial_cells: BTreeMap<(i64, i64, i64), Vec<usize>> = BTreeMap::new();
        for ref_index in 0..num_refs {
            let base = ref_index * 3;
            let cell_x = (ref_pts[base] / safe_bandwidth).floor() as i64;
            let cell_y = (ref_pts[base + 1] / safe_bandwidth).floor() as i64;
            let cell_z = (ref_pts[base + 2] / safe_bandwidth).floor() as i64;
            spatial_cells
                .entry((cell_x, cell_y, cell_z))
                .or_default()
                .push(ref_index);
        }

        let num_threads = max_parallel_threads();
        let chunk_len = ((num_queries + num_threads - 1) / num_threads).max(1);
        let cells_ref = &spatial_cells;

        std::thread::scope(|scope| {
            for (chunk_id, out_chunk) in projected_flat.chunks_mut(chunk_len * 3).enumerate() {
                let start_query = chunk_id * chunk_len;
                scope.spawn(move || {
                    let mut local_indices: Vec<usize> = Vec::with_capacity(64);
                    let local_count = out_chunk.len() / 3;
                    for local_offset in 0..local_count {
                        let query_index = start_query + local_offset;
                        if query_mask[query_index] == 0 {
                            continue;
                        }
                        let q_base = query_index * 3;
                        let anchor = [query_pts[q_base], query_pts[q_base + 1], query_pts[q_base + 2]];
                        let mut cur_pos = anchor;
                        let norm_raw = [
                            query_norms[q_base],
                            query_norms[q_base + 1],
                            query_norms[q_base + 2],
                        ];
                        let norm_len = vec3_norm(norm_raw);
                        if norm_len <= 1e-12 {
                            continue;
                        }
                        let mut cur_norm = vec3_scale(norm_raw, 1.0 / norm_len);

                        let center_x = (anchor[0] / safe_bandwidth).floor() as i64;
                        let center_y = (anchor[1] / safe_bandwidth).floor() as i64;
                        let center_z = (anchor[2] / safe_bandwidth).floor() as i64;
                        local_indices.clear();
                        let search_rad_sq = safe_bandwidth * safe_bandwidth;

                        for dx in -1..=1 {
                            for dy in -1..=1 {
                                for dz in -1..=1 {
                                    if let Some(cell_list) = cells_ref.get(&(center_x + dx, center_y + dy, center_z + dz)) {
                                        for &ref_index in cell_list {
                                            let r_base = ref_index * 3;
                                            let sample_pt = [ref_pts[r_base], ref_pts[r_base + 1], ref_pts[r_base + 2]];
                                            let dist_sq = vec3_norm_sq(vec3_sub(anchor, sample_pt));
                                            if dist_sq <= search_rad_sq {
                                                local_indices.push(ref_index);
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        if local_indices.len() < 4 {
                            continue;
                        }

                        let mut prev_implicit = 0.0_f64;
                        for iter_step in 0..iters {
                            let mut sum_weight = 0.0_f64;
                            let mut sum_signed = 0.0_f64;
                            let mut sum_norm = [0.0_f64; 3];

                            for &ref_index in &local_indices {
                                let r_base = ref_index * 3;
                                let sample_pt = [ref_pts[r_base], ref_pts[r_base + 1], ref_pts[r_base + 2]];
                                let sample_norm = [ref_norms[r_base], ref_norms[r_base + 1], ref_norms[r_base + 2]];

                                let norm_align = vec3_dot(cur_norm, sample_norm);
                                if norm_align <= 0.25 {
                                    continue;
                                }

                                let offset_vec = vec3_sub(cur_pos, sample_pt);
                                let dist_sq = vec3_norm_sq(offset_vec);
                                let ratio_sq = dist_sq * inv_bandwidth_sq;
                                if ratio_sq >= 1.0 {
                                    continue;
                                }
                                let wendland = (1.0 - ratio_sq).powi(4);
                                let norm_diff_sq = vec3_norm_sq(vec3_sub(cur_norm, sample_norm));
                                let weight_normal = (-norm_diff_sq / safe_sigma_n_sq).exp();
                                let hermite_inv = 1.0 / (1.0 + norm_align);
                                let hermite_dir = [
                                    (cur_norm[0] + sample_norm[0]) * hermite_inv,
                                    (cur_norm[1] + sample_norm[1]) * hermite_inv,
                                    (cur_norm[2] + sample_norm[2]) * hermite_inv,
                                ];
                                let signed_proj = vec3_dot(offset_vec, hermite_dir);
                                let weight_resid = if iter_step == 0 {
                                    1.0
                                } else {
                                    let resid_diff = signed_proj - prev_implicit;
                                    (-(resid_diff * resid_diff) / safe_sigma_r_sq).exp()
                                };
                                let sample_weight = ref_areas[ref_index].max(1e-12) * wendland * weight_normal * weight_resid;
                                if sample_weight <= 1e-18 {
                                    continue;
                                }
                                sum_weight += sample_weight;
                                sum_signed += sample_weight * signed_proj;
                                sum_norm[0] += sample_weight * sample_norm[0];
                                sum_norm[1] += sample_weight * sample_norm[1];
                                sum_norm[2] += sample_weight * sample_norm[2];
                            }

                            if sum_weight <= 1e-18 {
                                break;
                            }
                            let avg_norm_len = vec3_norm(sum_norm);
                            if avg_norm_len <= 1e-12 {
                                break;
                            }
                            let implicit_f = sum_signed / sum_weight;
                            let next_norm = vec3_scale(sum_norm, 1.0 / avg_norm_len);
                            let move_step = implicit_f.clamp(-step_clamp, step_clamp);
                            cur_pos = vec3_sub(cur_pos, vec3_scale(next_norm, move_step));
                            cur_norm = next_norm;
                            prev_implicit = implicit_f - move_step;
                        }

                        let total_disp = vec3_sub(cur_pos, anchor);
                        let disp_len = vec3_norm(total_disp);
                        if disp_len > safe_max_shift && disp_len > 1e-18 {
                            cur_pos = vec3_add(anchor, vec3_scale(total_disp, safe_max_shift / disp_len));
                        }
                        let local_out_base = local_offset * 3;
                        out_chunk[local_out_base] = cur_pos[0];
                        out_chunk[local_out_base + 1] = cur_pos[1];
                        out_chunk[local_out_base + 2] = cur_pos[2];
                    }
                });
            }
        });

                        *out_points = RustU64Buffer::from_f64_slice(&projected_flat);
        0
    });
    kernel_result.unwrap_or(-1)
}

#[derive(Clone)]
pub struct IndexedTriangleRecord {
    pub tri_idx: usize,
    pub vertex_a: [f64; 3],
    pub vertex_b: [f64; 3],
    pub vertex_c: [f64; 3],
    pub unit_normal: [f64; 3],
    pub centroid: [f64; 3],
    pub box_min: [f64; 3],
    pub box_max: [f64; 3],
    pub valid_normal: bool,
}

#[derive(Clone)]
pub struct TriangleBvhNode {
    pub box_min: [f64; 3],
    pub box_max: [f64; 3],
    pub left_or_start: usize,
    pub right_or_count: usize,
    pub is_leaf: bool,
}

#[inline]
pub(crate) fn compute_triangle_barycentric(
    point: [f64; 3],
    vertex_a: [f64; 3],
    vertex_b: [f64; 3],
    vertex_c: [f64; 3],
) -> [f64; 3] {
    let v0 = vec3_sub(vertex_b, vertex_a);
    let v1 = vec3_sub(vertex_c, vertex_a);
    let v2 = vec3_sub(point, vertex_a);
    let d00 = vec3_dot(v0, v0);
    let d01 = vec3_dot(v0, v1);
    let d11 = vec3_dot(v1, v1);
    let d20 = vec3_dot(v2, v0);
    let d21 = vec3_dot(v2, v1);
    let denom = d00 * d11 - d01 * d01;
    if denom.abs() <= 1e-24 {
        return [1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0];
    }
    let inv = 1.0 / denom;
    let mut wb = ((d11 * d20 - d01 * d21) * inv).clamp(0.0, 1.0);
    let mut wc = ((d00 * d21 - d01 * d20) * inv).clamp(0.0, 1.0);
    let mut wa = (1.0 - wb - wc).clamp(0.0, 1.0);
    let sum = wa + wb + wc;
    if sum > 1e-18 {
        wa /= sum;
        wb /= sum;
        wc /= sum;
        [wa, wb, wc]
    } else {
        [1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0]
    }
}

pub fn build_triangle_bvh_from_f64(
    verts_raw: &[f64],
    num_verts: usize,
    tris_raw: &[i64],
    num_tris: usize,
) -> (Vec<IndexedTriangleRecord>, Vec<TriangleBvhNode>) {
    let mut tri_records: Vec<IndexedTriangleRecord> = Vec::with_capacity(num_tris);
    for tri_idx in 0..num_tris {
        let t_base = tri_idx * 3;
        let vid_a = tris_raw[t_base];
        let vid_b = tris_raw[t_base + 1];
        let vid_c = tris_raw[t_base + 2];
        if vid_a < 0
            || vid_b < 0
            || vid_c < 0
            || (vid_a as usize) >= num_verts
            || (vid_b as usize) >= num_verts
            || (vid_c as usize) >= num_verts
        {
            continue;
        }
        let va_off = (vid_a as usize) * 3;
        let vb_off = (vid_b as usize) * 3;
        let vc_off = (vid_c as usize) * 3;
        let vertex_a = [verts_raw[va_off], verts_raw[va_off + 1], verts_raw[va_off + 2]];
        let vertex_b = [verts_raw[vb_off], verts_raw[vb_off + 1], verts_raw[vb_off + 2]];
        let vertex_c = [verts_raw[vc_off], verts_raw[vc_off + 1], verts_raw[vc_off + 2]];
        let cross_n = vec3_cross(vec3_sub(vertex_b, vertex_a), vec3_sub(vertex_c, vertex_a));
        let area_len = vec3_norm(cross_n);
        if area_len <= 1e-18 {
            continue;
        }
        let unit_normal = vec3_scale(cross_n, 1.0 / area_len);
        let centroid = [
            (vertex_a[0] + vertex_b[0] + vertex_c[0]) / 3.0,
            (vertex_a[1] + vertex_b[1] + vertex_c[1]) / 3.0,
            (vertex_a[2] + vertex_b[2] + vertex_c[2]) / 3.0,
        ];
        let box_min = [
            vertex_a[0].min(vertex_b[0]).min(vertex_c[0]),
            vertex_a[1].min(vertex_b[1]).min(vertex_c[1]),
            vertex_a[2].min(vertex_b[2]).min(vertex_c[2]),
        ];
        let box_max = [
            vertex_a[0].max(vertex_b[0]).max(vertex_c[0]),
            vertex_a[1].max(vertex_b[1]).max(vertex_c[1]),
            vertex_a[2].max(vertex_b[2]).max(vertex_c[2]),
        ];
        tri_records.push(IndexedTriangleRecord {
            tri_idx,
            vertex_a,
            vertex_b,
            vertex_c,
            unit_normal,
            centroid,
            box_min,
            box_max,
            valid_normal: true,
        });
    }
    let valid_count = tri_records.len();
    let mut bvh_nodes: Vec<TriangleBvhNode> = Vec::with_capacity((valid_count / 4).max(64));
    if valid_count > 0 {
        build_triangle_bvh_node(&mut tri_records, 0, valid_count, &mut bvh_nodes);
    }
    (tri_records, bvh_nodes)
}

pub(crate) fn build_triangle_bvh_node(
    tri_records: &mut [IndexedTriangleRecord],
    tri_start: usize,
    tri_end: usize,
    nodes: &mut Vec<TriangleBvhNode>,
) -> usize {
    let mut box_min = [f64::INFINITY; 3];
    let mut box_max = [f64::NEG_INFINITY; 3];
    let mut cent_min = [f64::INFINITY; 3];
    let mut cent_max = [f64::NEG_INFINITY; 3];

    for record in &tri_records[tri_start..tri_end] {
        for axis in 0..3 {
            if record.box_min[axis] < box_min[axis] {
                box_min[axis] = record.box_min[axis];
            }
            if record.box_max[axis] > box_max[axis] {
                box_max[axis] = record.box_max[axis];
            }
            if record.centroid[axis] < cent_min[axis] {
                cent_min[axis] = record.centroid[axis];
            }
            if record.centroid[axis] > cent_max[axis] {
                cent_max[axis] = record.centroid[axis];
            }
        }
    }

    let count = tri_end - tri_start;
    let node_index = nodes.len();
    if count <= 8 {
        nodes.push(TriangleBvhNode {
            box_min,
            box_max,
            left_or_start: tri_start,
            right_or_count: count,
            is_leaf: true,
        });
        return node_index;
    }

    let span = [
        cent_max[0] - cent_min[0],
        cent_max[1] - cent_min[1],
        cent_max[2] - cent_min[2],
    ];
    let split_axis = if span[1] > span[0] && span[1] >= span[2] {
        1usize
    } else if span[2] > span[0] && span[2] > span[1] {
        2usize
    } else {
        0usize
    };

    let split_index = tri_start + count / 2;
    if span[split_axis] > 1e-18 {
        let local_mid = split_index - tri_start;
        tri_records[tri_start..tri_end].select_nth_unstable_by(local_mid, |first, second| {
            first.centroid[split_axis]
                .partial_cmp(&second.centroid[split_axis])
                .unwrap_or(Ordering::Equal)
        });
    }

    nodes.push(TriangleBvhNode {
        box_min,
        box_max,
        left_or_start: 0,
        right_or_count: 0,
        is_leaf: false,
    });

    let left_child = build_triangle_bvh_node(tri_records, tri_start, split_index, nodes);
    let right_child = build_triangle_bvh_node(tri_records, split_index, tri_end, nodes);
    nodes[node_index].left_or_start = left_child;
    nodes[node_index].right_or_count = right_child;
    node_index
}

#[derive(Clone, Copy)]
pub struct BvhSurfaceHit {
    pub tri_idx: usize,
    pub barycentric: [f64; 3],
    pub closest_point: [f64; 3],
    pub raw_dot: f64,
}

pub fn query_triangle_bvh_hit(
    query_point: [f64; 3],
    query_normal: [f64; 3],
    has_query_normal: bool,
    max_dist_sq: f64,
    min_normal_dot: f64,
    signed_sign: f64,
    tri_records: &[IndexedTriangleRecord],
    bvh_nodes: &[TriangleBvhNode],
) -> Option<BvhSurfaceHit> {
    if bvh_nodes.is_empty() {
        return None;
    }

    let root_dist_sq = point_to_aabb_dist_sq(query_point, bvh_nodes[0].box_min, bvh_nodes[0].box_max);
    if root_dist_sq > max_dist_sq {
        return None;
    }

    let mut best_dist_sq = max_dist_sq;
    let mut best_point = query_point;
    let mut best_dot = 0.0_f64;
    let mut best_align = -1.0_f64;
    let mut best_record: Option<&IndexedTriangleRecord> = None;

    let mut stack = [(0usize, 0.0_f64); 96];
    let mut stack_top = 1usize;
    stack[0] = (0usize, root_dist_sq);

    while stack_top > 0 {
        stack_top -= 1;
        let (node_idx, node_box_dist_sq) = stack[stack_top];
        if node_box_dist_sq > best_dist_sq {
            continue;
        }
        let node = &bvh_nodes[node_idx];
        if node.is_leaf {
            let tri_end = node.left_or_start + node.right_or_count;
            for record in &tri_records[node.left_or_start..tri_end] {
                if !record.valid_normal {
                    continue;
                }
                if point_to_aabb_dist_sq(query_point, record.box_min, record.box_max) > best_dist_sq {
                    continue;
                }
                let raw_dot = if has_query_normal {
                    vec3_dot(query_normal, record.unit_normal)
                } else {
                    1.0
                };
                let align_score = if !has_query_normal {
                    1.0
                } else if signed_sign > 0.0 {
                    raw_dot
                } else if signed_sign < 0.0 {
                    -raw_dot
                } else {
                    raw_dot.abs()
                };
                if has_query_normal && align_score < min_normal_dot {
                    continue;
                }
                let (closest, dist_sq) = point_to_triangle_closest_and_dist_sq(
                    query_point,
                    record.vertex_a,
                    record.vertex_b,
                    record.vertex_c,
                );
                if dist_sq < best_dist_sq
                    || ((dist_sq - best_dist_sq).abs() <= 1e-18 && align_score > best_align)
                {
                    best_dist_sq = dist_sq;
                    best_point = closest;
                    best_dot = raw_dot;
                    best_align = align_score;
                    best_record = Some(record);
                }
            }
        } else {
            let left_idx = node.left_or_start;
            let right_idx = node.right_or_count;
            let left_dist_sq = point_to_aabb_dist_sq(query_point, bvh_nodes[left_idx].box_min, bvh_nodes[left_idx].box_max);
            let right_dist_sq = point_to_aabb_dist_sq(query_point, bvh_nodes[right_idx].box_min, bvh_nodes[right_idx].box_max);
            let left_valid = left_dist_sq <= best_dist_sq;
            let right_valid = right_dist_sq <= best_dist_sq;
            if left_valid && right_valid {
                if left_dist_sq <= right_dist_sq {
                    if stack_top + 2 <= stack.len() {
                        stack[stack_top] = (right_idx, right_dist_sq);
                        stack[stack_top + 1] = (left_idx, left_dist_sq);
                        stack_top += 2;
                    }
                } else if stack_top + 2 <= stack.len() {
                    stack[stack_top] = (left_idx, left_dist_sq);
                    stack[stack_top + 1] = (right_idx, right_dist_sq);
                    stack_top += 2;
                }
            } else if left_valid && stack_top + 1 <= stack.len() {
                stack[stack_top] = (left_idx, left_dist_sq);
                stack_top += 1;
            } else if right_valid && stack_top + 1 <= stack.len() {
                stack[stack_top] = (right_idx, right_dist_sq);
                stack_top += 1;
            }
        }
    }

    best_record.map(|rec| BvhSurfaceHit {
        tri_idx: rec.tri_idx,
        barycentric: compute_triangle_barycentric(best_point, rec.vertex_a, rec.vertex_b, rec.vertex_c),
        closest_point: best_point,
        raw_dot: best_dot,
    })
}

#[inline]
fn ray_aabb_enter(
    origin: [f64; 3],
    inv_dir: [f64; 3],
    box_min: [f64; 3],
    box_max: [f64; 3],
    max_t: f64,
) -> Option<f64> {
    let mut tmin = 0.0_f64;
    let mut tmax = max_t;
    for axis in 0..3 {
        let inv = inv_dir[axis];
        let mut t0 = (box_min[axis] - origin[axis]) * inv;
        let mut t1 = (box_max[axis] - origin[axis]) * inv;
        if inv < 0.0 {
            std::mem::swap(&mut t0, &mut t1);
        }
        if t0.is_nan() || t1.is_nan() {
            if origin[axis] < box_min[axis] || origin[axis] > box_max[axis] {
                return None;
            }
            continue;
        }
        if t0 > tmin {
            tmin = t0;
        }
        if t1 < tmax {
            tmax = t1;
        }
        if tmin > tmax {
            return None;
        }
    }
    Some(tmin)
}

/// BVH ray-triangle hit along `ray_dir` in `[0.0, max_t]` subject to face normal dot >= `min_face_dot`.
pub fn raycast_triangle_bvh(
    origin: [f64; 3],
    ray_dir: [f64; 3],
    ref_normal: [f64; 3],
    min_face_dot: f64,
    max_t: f64,
    tri_records: &[IndexedTriangleRecord],
    bvh_nodes: &[TriangleBvhNode],
) -> Option<(usize, [f64; 3], f64)> {
    if bvh_nodes.is_empty() {
        return None;
    }
    let inv_dir = [
        if ray_dir[0].abs() > 1e-18 { 1.0 / ray_dir[0] } else { f64::INFINITY },
        if ray_dir[1].abs() > 1e-18 { 1.0 / ray_dir[1] } else { f64::INFINITY },
        if ray_dir[2].abs() > 1e-18 { 1.0 / ray_dir[2] } else { f64::INFINITY },
    ];
    let root_enter = ray_aabb_enter(origin, inv_dir, bvh_nodes[0].box_min, bvh_nodes[0].box_max, max_t)?;
    let mut best_t = max_t;
    let mut best_tri = 0usize;
    let mut best_bary = [1.0, 0.0, 0.0];
    let mut found = false;

    let mut stack = [(0usize, 0.0_f64); 96];
    let mut stack_top = 1usize;
    stack[0] = (0usize, root_enter);

    while stack_top > 0 {
        stack_top -= 1;
        let (node_idx, node_enter) = stack[stack_top];
        if node_enter > best_t {
            continue;
        }
        let node = &bvh_nodes[node_idx];
        if node.is_leaf {
            let tri_end = node.left_or_start + node.right_or_count;
            for rec in &tri_records[node.left_or_start..tri_end] {
                if !rec.valid_normal || vec3_dot(rec.unit_normal, ref_normal) < min_face_dot {
                    continue;
                }
                let e1 = vec3_sub(rec.vertex_b, rec.vertex_a);
                let e2 = vec3_sub(rec.vertex_c, rec.vertex_a);
                let pvec = vec3_cross(ray_dir, e2);
                let det = vec3_dot(e1, pvec);
                if det.abs() < 1e-16 {
                    continue;
                }
                let inv_det = 1.0 / det;
                let tvec = vec3_sub(origin, rec.vertex_a);
                let u = vec3_dot(tvec, pvec) * inv_det;
                if u < -1e-6 || u > 1.0 + 1e-6 {
                    continue;
                }
                let qvec = vec3_cross(tvec, e1);
                let v = vec3_dot(ray_dir, qvec) * inv_det;
                if v < -1e-6 || u + v > 1.0 + 1e-6 {
                    continue;
                }
                let t = vec3_dot(e2, qvec) * inv_det;
                if t >= -1e-7 && t < best_t {
                    best_t = t.max(0.0);
                    best_tri = rec.tri_idx;
                    let cu = u.clamp(0.0, 1.0);
                    let cv = v.clamp(0.0, 1.0 - cu);
                    let cw = (1.0 - cu - cv).max(0.0);
                    let sum = cw + cu + cv;
                    best_bary = [cw / sum, cu / sum, cv / sum];
                    found = true;
                }
            }
        } else {
            let left_idx = node.left_or_start;
            let right_idx = node.right_or_count;
            let left_enter = ray_aabb_enter(origin, inv_dir, bvh_nodes[left_idx].box_min, bvh_nodes[left_idx].box_max, best_t);
            let right_enter = ray_aabb_enter(origin, inv_dir, bvh_nodes[right_idx].box_min, bvh_nodes[right_idx].box_max, best_t);
            match (left_enter, right_enter) {
                (Some(lt), Some(rt)) => {
                    if lt <= rt {
                        if stack_top + 2 <= stack.len() {
                            stack[stack_top] = (right_idx, rt);
                            stack[stack_top + 1] = (left_idx, lt);
                            stack_top += 2;
                        }
                    } else if stack_top + 2 <= stack.len() {
                        stack[stack_top] = (left_idx, lt);
                        stack[stack_top + 1] = (right_idx, rt);
                        stack_top += 2;
                    }
                }
                (Some(lt), None) => {
                    if stack_top + 1 <= stack.len() {
                        stack[stack_top] = (left_idx, lt);
                        stack_top += 1;
                    }
                }
                (None, Some(rt)) => {
                    if stack_top + 1 <= stack.len() {
                        stack[stack_top] = (right_idx, rt);
                        stack_top += 1;
                    }
                }
                (None, None) => {}
            }
        }
    }

    if found {
        Some((best_tri, best_bary, best_t))
    } else {
        None
    }
}

fn query_triangle_bvh(
    query_point: [f64; 3],
    query_normal: [f64; 3],
    has_query_normal: bool,
    max_dist_sq: f64,
    min_normal_dot: f64,
    signed_sign: f64,
    tri_records: &[IndexedTriangleRecord],
    bvh_nodes: &[TriangleBvhNode],
) -> ([f64; 3], bool, f64) {
    match query_triangle_bvh_hit(
        query_point,
        query_normal,
        has_query_normal,
        max_dist_sq,
        min_normal_dot,
        signed_sign,
        tri_records,
        bvh_nodes,
    ) {
        Some(hit) => (hit.closest_point, true, hit.raw_dot),
        None => (query_point, false, 0.0),
    }
}

fn detect_bvh_signed_mode(
    queries_raw: &[f64],
    query_normals_raw: &[f64],
    num_queries: usize,
    tri_records: &[IndexedTriangleRecord],
    bvh_nodes: &[TriangleBvhNode],
) -> f64 {
    let sample_limit = num_queries.min(512);
    if sample_limit == 0 || bvh_nodes.is_empty() {
        return 0.0;
    }
    let stride = (num_queries / sample_limit).max(1);
    let mut pos_votes = 0usize;
    let mut neg_votes = 0usize;
    let mut total_votes = 0usize;

    let mut q_idx = 0usize;
    while q_idx < num_queries && total_votes < sample_limit {
        let base = q_idx * 3;
        let query_pt = [queries_raw[base], queries_raw[base + 1], queries_raw[base + 2]];
        let raw_n = [
            query_normals_raw[base],
            query_normals_raw[base + 1],
            query_normals_raw[base + 2],
        ];
        let n_len = vec3_norm(raw_n);
        if n_len > 1e-12 {
            let unit_qn = vec3_scale(raw_n, 1.0 / n_len);
            let (_, hit, raw_dot) = query_triangle_bvh(
                query_pt,
                unit_qn,
                true,
                f64::INFINITY,
                0.25,
                0.0,
                tri_records,
                bvh_nodes,
            );
            if hit {
                total_votes += 1;
                if raw_dot > 0.25 {
                    pos_votes += 1;
                } else if raw_dot < -0.25 {
                    neg_votes += 1;
                }
            }
        }
        q_idx += stride;
    }

    if total_votes < 8 {
        return 0.0;
    }
    let pos_frac = pos_votes as f64 / total_votes as f64;
    let neg_frac = neg_votes as f64 / total_votes as f64;
    if pos_frac >= 0.82 && neg_frac <= 0.15 {
        1.0
    } else if neg_frac >= 0.82 && pos_frac <= 0.15 {
        -1.0
    } else {
        0.0
    }
}

/// Exact parallel AABB-BVH closest-point query onto indexed triangles with normal-alignment bias.
/// `signed_mode`: 0 = unsigned |dot| >= min_normal_dot, 1 = signed +dot >= min_normal_dot, 2 = auto.
#[no_mangle]
pub unsafe extern "C" fn rust_closest_point_on_triangles_normal_bvh(
    queries_ptr: *const f64,
    query_normals_ptr: *const f64,
    num_queries: usize,
    ref_verts_ptr: *const f64,
    num_ref_verts: usize,
    ref_tris_ptr: *const i64,
    num_ref_tris: usize,
    max_distance: f64,
    min_normal_dot: f64,
    signed_mode: i32,
    out_closest_pts: *mut RustU64Buffer,
    out_matched: *mut RustU64Buffer,
) -> i32 {
    let kernel_result = catch_unwind(|| {
        if out_closest_pts.is_null() || out_matched.is_null() {
            return -1;
        }
        if num_queries == 0 {
            *out_closest_pts = RustU64Buffer::empty();
            *out_matched = RustU64Buffer::empty();
            return 0;
        }
        if queries_ptr.is_null() || query_normals_ptr.is_null() {
            return -1;
        }
        let queries_raw = std::slice::from_raw_parts(queries_ptr, num_queries * 3);
        let query_normals_raw = std::slice::from_raw_parts(query_normals_ptr, num_queries * 3);
        if num_ref_verts == 0 || num_ref_tris == 0 || ref_verts_ptr.is_null() || ref_tris_ptr.is_null() {
            *out_closest_pts = RustU64Buffer::from_f64_slice(queries_raw);
            let misses = vec![0_i64; num_queries];
            *out_matched = RustU64Buffer::from_i64_slice(&misses);
            return 0;
        }

        let ref_verts_raw = std::slice::from_raw_parts(ref_verts_ptr, num_ref_verts * 3);
        let ref_tris_raw = std::slice::from_raw_parts(ref_tris_ptr, num_ref_tris * 3);

        let (mut tri_records, bvh_nodes) =
            build_triangle_bvh_from_f64(ref_verts_raw, num_ref_verts, ref_tris_raw, num_ref_tris);
        if tri_records.is_empty() {
            *out_closest_pts = RustU64Buffer::from_f64_slice(queries_raw);
            let misses = vec![0_i64; num_queries];
            *out_matched = RustU64Buffer::from_i64_slice(&misses);
            return 0;
        }
        let valid_count = tri_records.len();
        let _ = &mut tri_records;

        let signed_sign = match signed_mode {
            1 => 1.0,
            2 => detect_bvh_signed_mode(queries_raw, query_normals_raw, num_queries, &tri_records, &bvh_nodes),
            _ => 0.0,
        };
        let max_dist_sq = if max_distance.is_finite() && max_distance > 0.0 {
            max_distance * max_distance
        } else {
            f64::INFINITY
        };
        let safe_min_dot = min_normal_dot.clamp(-1.0, 0.99);

        let mut out_pts_flat = vec![0.0_f64; num_queries * 3];
        let mut out_matched_vec = vec![0_i64; num_queries];

        let thread_count = if num_queries >= 512 && valid_count >= 512 {
            max_parallel_threads()
        } else {
            1
        };
        let chunk_size = (num_queries + thread_count - 1) / thread_count;

        std::thread::scope(|scope| {
            for (chunk_idx, (pts_chunk, hit_chunk)) in out_pts_flat
                .chunks_mut(chunk_size * 3)
                .zip(out_matched_vec.chunks_mut(chunk_size))
                .enumerate()
            {
                let query_offset = chunk_idx * chunk_size;
                let records_ref = &tri_records;
                let nodes_ref = &bvh_nodes;
                scope.spawn(move || {
                    for (local_idx, hit_slot) in hit_chunk.iter_mut().enumerate() {
                        let q_idx = query_offset + local_idx;
                        let base = q_idx * 3;
                        let query_pt = [queries_raw[base], queries_raw[base + 1], queries_raw[base + 2]];
                        let raw_n = [
                            query_normals_raw[base],
                            query_normals_raw[base + 1],
                            query_normals_raw[base + 2],
                        ];
                        let n_len = vec3_norm(raw_n);
                        let (unit_qn, has_qn) = if n_len > 1e-12 {
                            (vec3_scale(raw_n, 1.0 / n_len), true)
                        } else {
                            ([0.0, 0.0, 1.0], false)
                        };
                        let (closest_pt, matched, _) = query_triangle_bvh(
                            query_pt,
                            unit_qn,
                            has_qn,
                            max_dist_sq,
                            safe_min_dot,
                            signed_sign,
                            records_ref,
                            nodes_ref,
                        );
                        let local_base = local_idx * 3;
                        pts_chunk[local_base] = closest_pt[0];
                        pts_chunk[local_base + 1] = closest_pt[1];
                        pts_chunk[local_base + 2] = closest_pt[2];
                        *hit_slot = if matched { 1 } else { 0 };
                    }
                });
            }
        });

        *out_closest_pts = RustU64Buffer::from_f64_slice(&out_pts_flat);
        *out_matched = RustU64Buffer::from_i64_slice(&out_matched_vec);
        0
    });
    kernel_result.unwrap_or(-1)
}

#[cfg(test)]
mod tests {
    use super::*;

    unsafe fn unpack_f64_buf(buffer: RustU64Buffer) -> Vec<f64> {
        let mut out = Vec::with_capacity(buffer.len);
        if !buffer.ptr.is_null() && buffer.len > 0 {
            let slice = std::slice::from_raw_parts(buffer.ptr, buffer.len);
            for &bits in slice {
                out.push(f64::from_bits(bits));
            }
        }
        crate::quad_retopo_free_u64_buffer(buffer);
        out
    }

    unsafe fn unpack_i64_buf(buffer: RustU64Buffer) -> Vec<i64> {
        let mut out = Vec::with_capacity(buffer.len);
        if !buffer.ptr.is_null() && buffer.len > 0 {
            let slice = std::slice::from_raw_parts(buffer.ptr, buffer.len);
            for &bits in slice {
                out.push(bits as i64);
            }
        }
        crate::quad_retopo_free_u64_buffer(buffer);
        out
    }

    #[test]
    fn closest_point_on_triangles_within_radius_hits_face_and_edge() {
        let tris: [f32; 9] = [0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.0];
        let queries: [f32; 9] = [
            0.25, 0.25, 0.2,
            0.5, -0.1, 0.1,
            2.0, 2.0, 2.0,
        ];
        let mut out_pts = RustU64Buffer::empty();
        let mut out_norms = RustU64Buffer::empty();
        let mut out_dists = RustU64Buffer::empty();
        let status = unsafe {
            rust_closest_point_on_triangles_within_radius(
                queries.as_ptr(),
                3,
                tris.as_ptr(),
                1,
                0.5,
                &mut out_pts,
                &mut out_norms,
                &mut out_dists,
            )
        };
        assert_eq!(status, 0);
        let pts = unsafe { unpack_f64_buf(out_pts) };
        let norms = unsafe { unpack_f64_buf(out_norms) };
        let dists = unsafe { unpack_f64_buf(out_dists) };
        assert!((pts[0] - 0.25).abs() < 1e-6 && (pts[1] - 0.25).abs() < 1e-6 && pts[2].abs() < 1e-6);
        assert!((norms[2] - 1.0).abs() < 1e-6);
        assert!((dists[0] - 0.2).abs() < 1e-6);
        assert!((pts[3] - 0.5).abs() < 1e-6 && pts[4].abs() < 1e-6 && pts[5].abs() < 1e-6);
        assert!((dists[1] - (0.02_f64).sqrt()).abs() < 1e-6);
        assert!(dists[2] > 0.5);
    }

    #[test]
    fn prism_distance_preserves_sharp_90deg_exterior_corner_and_flat_rim() {
        // Two perpendicular triangles meeting along (x=0, y in [0,1], z=0) forming an exterior 90-deg corner,
        // with a flat horizontal open rim edge along (x=0, y=1, z in [-1, 0]).
        let tris: [f32; 18] = [
            0.0, 1.0, -1.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0,
            -1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0,
        ];
        let radius = 0.1_f32;
        let queries: [f32; 9] = [
            radius, 0.5, radius,
            radius, 0.5, 0.5 * radius,
            0.5 * radius, 1.0 + radius, -0.5,
        ];

        let planar_flags: [u8; 2] = [1, 1];
        let mut out_dists = RustU64Buffer::empty();
        let status_d = unsafe {
            rust_prism_distance_within_radius(
                queries.as_ptr(),
                3,
                tris.as_ptr(),
                2,
                planar_flags.as_ptr(),
                0.25,
                &mut out_dists,
            )
        };
        assert_eq!(status_d, 0);
        let d_only = unsafe { unpack_f64_buf(out_dists) };
        assert!((d_only[0] - radius as f64).abs() < 1e-5);
        assert!((d_only[1] - radius as f64).abs() < 1e-5);
        assert!((d_only[2] - radius as f64).abs() < 1e-5);

        let mut out_pts = RustU64Buffer::empty();
        let mut out_norms = RustU64Buffer::empty();
        let mut out_prism = RustU64Buffer::empty();
        let mut out_hit_planar = RustU64Buffer::empty();
        let status_c = unsafe {
            rust_closest_point_prism_within_radius(
                queries.as_ptr(),
                3,
                tris.as_ptr(),
                2,
                planar_flags.as_ptr(),
                0.25,
                &mut out_pts,
                &mut out_norms,
                &mut out_prism,
                &mut out_hit_planar,
            )
        };
        assert_eq!(status_c, 0);
        let _pts = unsafe { unpack_f64_buf(out_pts) };
        let norms = unsafe { unpack_f64_buf(out_norms) };
        let prism = unsafe { unpack_f64_buf(out_prism) };
        let hit_planar = unsafe { unpack_i64_buf(out_hit_planar) };
        assert!((prism[0] - radius as f64).abs() < 1e-5);
        assert!((prism[1] - radius as f64).abs() < 1e-5);
        assert!((norms[3].abs() - 1.0).abs() < 1e-5 && norms[4].abs() < 1e-5 && norms[5].abs() < 1e-5);
        assert!((prism[2] - radius as f64).abs() < 1e-5);
        assert_eq!(hit_planar, vec![1, 1, 1]);

        // Curved triangles (is_planar = 0) must fall back to smooth Euclidean L2 distance sqrt(2)*r.
        let curved_flags: [u8; 2] = [0, 0];
        let mut out_curved_dists = RustU64Buffer::empty();
        let mut out_c_pts = RustU64Buffer::empty();
        let mut out_c_norms = RustU64Buffer::empty();
        let mut out_c_dists = RustU64Buffer::empty();
        let mut out_c_planar = RustU64Buffer::empty();
        let status_cd = unsafe {
            rust_prism_distance_within_radius(
                queries.as_ptr(),
                3,
                tris.as_ptr(),
                2,
                curved_flags.as_ptr(),
                0.25,
                &mut out_curved_dists,
            )
        };
        assert_eq!(status_cd, 0);
        let curved_d = unsafe { unpack_f64_buf(out_curved_dists) };
        let expected_diag = (2.0_f64).sqrt() * (radius as f64);
        assert!((curved_d[0] - expected_diag).abs() < 1e-5);

        let status_cc = unsafe {
            rust_closest_point_prism_within_radius(
                queries.as_ptr(),
                3,
                tris.as_ptr(),
                2,
                curved_flags.as_ptr(),
                0.25,
                &mut out_c_pts,
                &mut out_c_norms,
                &mut out_c_dists,
                &mut out_c_planar,
            )
        };
        assert_eq!(status_cc, 0);
        let _c_pts = unsafe { unpack_f64_buf(out_c_pts) };
        let _c_norms = unsafe { unpack_f64_buf(out_c_norms) };
        let c_dists = unsafe { unpack_f64_buf(out_c_dists) };
        let c_planar = unsafe { unpack_i64_buf(out_c_planar) };
        assert!((c_dists[0] - expected_diag).abs() < 1e-5);
        assert_eq!(c_planar, vec![0, 0, 0]);
    }

    #[test]
    fn normal_bvh_respects_thin_fin_orientation_and_large_triangle_past_k10() {
        // Thin fin: top face at z = 0.02 (normal +Z) and bottom face at z = 0.0 (normal -Z),
        // plus a large off-center floor triangle whose centroid is far from (0.1, 0.1) while
        // 16 tiny triangles cluster near (2.0, 0.0, 0.0) so a naive k=10 centroid lookup fails.
        let mut verts: Vec<f64> = vec![
            // Top face of fin (verts 0..3): (0,0,0.02), (1,0,0.02), (1,1,0.02), (0,1,0.02)
            0.0, 0.0, 0.02,
            1.0, 0.0, 0.02,
            1.0, 1.0, 0.02,
            0.0, 1.0, 0.02,
            // Bottom face of fin (verts 4..7): wound to point -Z
            0.0, 0.0, 0.0,
            1.0, 0.0, 0.0,
            1.0, 1.0, 0.0,
            0.0, 1.0, 0.0,
            // Huge triangle covering x in [-10, 10], y in [2, 22], z = 0.02 (centroid near (0, 12, 0.02))
            -10.0, 2.0, 0.02,
            10.0, 2.0, 0.02,
            0.0, 22.0, 0.02,
        ];
        let mut tris: Vec<i64> = vec![
            0, 1, 2,
            0, 2, 3,
            4, 6, 5,
            4, 7, 6,
            8, 9, 10,
        ];
        for strip_idx in 0..16 {
            let x0 = (strip_idx as f64) * 0.01;
            let base_v = (verts.len() / 3) as i64;
            verts.extend_from_slice(&[
                x0, 2.5, 1.0,
                x0 + 0.005, 2.5, 1.0,
                x0 + 0.002, 2.51, 1.0,
            ]);
            tris.extend_from_slice(&[base_v, base_v + 1, base_v + 2]);
        }

        // 10 well-oriented queries plus our target query at (0.5, 0.5, 0.005) closer to bottom (0.0)
        // than top (0.02), and one query above the huge triangle edge at (0.0, 2.05, 0.05).
        let mut queries: Vec<f64> = Vec::new();
        let mut q_norms: Vec<f64> = Vec::new();
        for i in 0..10 {
            let offset = 0.1 + 0.08 * (i as f64);
            queries.extend_from_slice(&[offset, 0.5, 0.03]);
            q_norms.extend_from_slice(&[0.0, 0.0, 1.0]);
        }
        queries.extend_from_slice(&[0.5, 0.5, 0.005, 0.0, 2.05, 0.05]);
        q_norms.extend_from_slice(&[0.0, 0.0, 1.0, 0.0, 0.0, 1.0]);

        let num_q = queries.len() / 3;
        let mut out_pts = RustU64Buffer::empty();
        let mut out_hits = RustU64Buffer::empty();
        let rc_auto = unsafe {
            rust_closest_point_on_triangles_normal_bvh(
                queries.as_ptr(),
                q_norms.as_ptr(),
                num_q,
                verts.as_ptr(),
                verts.len() / 3,
                tris.as_ptr(),
                tris.len() / 3,
                2.0,
                0.25,
                2,
                &mut out_pts,
                &mut out_hits,
            )
        };
        assert_eq!(rc_auto, 0);
        let pts = unsafe { unpack_f64_buf(out_pts) };
        let hits = unsafe { unpack_i64_buf(out_hits) };
        assert_eq!(hits[10], 1);
        assert_eq!(hits[11], 1);
        // Query 10 (z=0.005, normal=+Z) must snap to z=0.02 top face, NOT closer z=0.0 backface.
        assert!((pts[10 * 3 + 2] - 0.02).abs() < 1e-6);
        // Query 11 above the huge triangle must hit z=0.02 despite far centroid and 16 closer strips at z=1.0.
        assert!((pts[11 * 3 + 2] - 0.02).abs() < 1e-6);
    }
}
