// CodePawl Anvil, AGPL-3.0-only. Android subset adapted 2026-12-20. See NOTICE.
//! Native Stage 3 primal lattice contraction and quad-vertex relaxation kernels.

use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::f64::consts::PI;
use std::panic::catch_unwind;

use crate::{
    canonical_edge_key, is_boundary_vertex_tris, load_vec3, pack_edge_u64, store_vec3,
    tri_collapse_preserves_manifold_with_boundary, vec3_add, vec3_cross, vec3_dot, vec3_norm,
    vec3_scale, vec3_sub, RustU64Buffer,
};

#[inline]
fn add_unique_usize(list: &mut Vec<usize>, value: usize) {
    if !list.contains(&value) {
        list.push(value);
    }
}

#[inline]
fn remove_usize(list: &mut Vec<usize>, value: usize) {
    if let Some(pos) = list.iter().position(|&item| item == value) {
        list.swap_remove(pos);
    }
}

#[inline]
fn compute_single_quad_min_jacobian(corners: &[[f64; 3]; 4]) -> f64 {
    let diag_a = vec3_sub(corners[2], corners[0]);
    let diag_b = vec3_sub(corners[3], corners[1]);
    let normal = vec3_cross(diag_a, diag_b);
    let norm_len = vec3_norm(normal);
    if norm_len <= 1e-14 {
        return -1.0;
    }
    let unit_normal = vec3_scale(normal, 1.0 / norm_len);
    let mut min_jac = 1.0_f64;
    for corner_index in 0..4 {
        let next_index = (corner_index + 1) % 4;
        let prev_index = (corner_index + 3) % 4;
        let edge_fwd = vec3_sub(corners[next_index], corners[corner_index]);
        let edge_bwd = vec3_sub(corners[prev_index], corners[corner_index]);
        let denom = vec3_norm(edge_fwd) * vec3_norm(edge_bwd);
        if denom <= 1e-14 {
            return -1.0;
        }
        let signed_area = vec3_dot(vec3_cross(edge_fwd, edge_bwd), unit_normal);
        let corner_jac = signed_area / denom;
        if corner_jac < min_jac {
            min_jac = corner_jac;
        }
    }
    min_jac
}

/// Exact Rust port of `_relax_free_verts` inside `optimize_quad_topology_v5`.
#[no_mangle]
pub unsafe extern "C" fn rust_relax_free_quad_verts(
    verts_ptr: *const f64,
    num_verts: usize,
    quads_ptr: *const i64,
    num_quads: usize,
    locked_mask_ptr: *const u8,
    num_relax: i32,
    out_verts: *mut RustU64Buffer,
) -> i32 {
    let result = catch_unwind(|| {
        if out_verts.is_null() {
            return -1;
        }
        let mut verts = if num_verts > 0 {
            std::slice::from_raw_parts(verts_ptr, num_verts * 3).to_vec()
        } else {
            Vec::new()
        };
        if num_verts == 0 || num_quads == 0 || num_relax <= 0 {
            *out_verts = RustU64Buffer::from_f64_slice(&verts);
            return 0;
        }
        let quads = std::slice::from_raw_parts(quads_ptr, num_quads * 4);
        let locked_mask = std::slice::from_raw_parts(locked_mask_ptr, num_verts);

        let mut vert_quads: Vec<Vec<usize>> = vec![Vec::with_capacity(6); num_verts];
        let mut vert_nbrs: Vec<Vec<usize>> = vec![Vec::with_capacity(6); num_verts];
        let mut edge_counts: BTreeMap<u64, usize> = BTreeMap::new();
        let mut vert_norms: Vec<[f64; 3]> = vec![[0.0; 3]; num_verts];

        for quad_id in 0..num_quads {
            let q0 = quads[quad_id * 4] as usize;
            let q1 = quads[quad_id * 4 + 1] as usize;
            let q2 = quads[quad_id * 4 + 2] as usize;
            let q3 = quads[quad_id * 4 + 3] as usize;
            let quad_verts = [q0, q1, q2, q3];
            let p0 = load_vec3(&verts, q0);
            let p1 = load_vec3(&verts, q1);
            let p2 = load_vec3(&verts, q2);
            let p3 = load_vec3(&verts, q3);
            let quad_norm = vec3_cross(vec3_sub(p2, p0), vec3_sub(p3, p1));
            for corner in 0..4 {
                let va = quad_verts[corner];
                let vb = quad_verts[(corner + 1) % 4];
                add_unique_usize(&mut vert_quads[va], quad_id);
                add_unique_usize(&mut vert_nbrs[va], vb);
                add_unique_usize(&mut vert_nbrs[vb], va);
                *edge_counts.entry(pack_edge_u64(va, vb)).or_insert(0) += 1;
                vert_norms[va] = vec3_add(vert_norms[va], quad_norm);
            }
        }

        let mut is_boundary = vec![false; num_verts];
        for (&packed, &count) in &edge_counts {
            if count == 1 {
                let va = (packed >> 32) as usize;
                let vb = (packed & 0xFFFF_FFFF) as usize;
                is_boundary[va] = true;
                is_boundary[vb] = true;
            }
        }
        for vert_id in 0..num_verts {
            let len = vec3_norm(vert_norms[vert_id]).max(1e-12);
            vert_norms[vert_id] = vec3_scale(vert_norms[vert_id], 1.0 / len);
        }

        for _pass in 0..num_relax {
            let mut next_verts = verts.clone();
            for vert_id in 0..num_verts {
                if locked_mask[vert_id] != 0
                    || is_boundary[vert_id]
                    || vert_nbrs[vert_id].is_empty()
                {
                    continue;
                }
                let cur_pos = load_vec3(&verts, vert_id);
                let mut mean_nbr = [0.0; 3];
                for &nbr in &vert_nbrs[vert_id] {
                    mean_nbr = vec3_add(mean_nbr, load_vec3(&verts, nbr));
                }
                mean_nbr = vec3_scale(mean_nbr, 1.0 / (vert_nbrs[vert_id].len() as f64));
                let delta = vec3_sub(mean_nbr, cur_pos);
                let vn = vert_norms[vert_id];
                let tan_delta = vec3_sub(delta, vec3_scale(vn, vec3_dot(delta, vn)));
                let cand = vec3_add(cur_pos, vec3_scale(tan_delta, 0.45));

                let mut before_min = f64::INFINITY;
                for &quad_id in &vert_quads[vert_id] {
                    let q0 = quads[quad_id * 4] as usize;
                    let q1 = quads[quad_id * 4 + 1] as usize;
                    let q2 = quads[quad_id * 4 + 2] as usize;
                    let q3 = quads[quad_id * 4 + 3] as usize;
                    let corners = [
                        load_vec3(&verts, q0),
                        load_vec3(&verts, q1),
                        load_vec3(&verts, q2),
                        load_vec3(&verts, q3),
                    ];
                    let sj = compute_single_quad_min_jacobian(&corners);
                    if sj < before_min {
                        before_min = sj;
                    }
                }
                let floor_sj = (before_min - 0.01).min(0.03);
                let mut ok = true;
                for &quad_id in &vert_quads[vert_id] {
                    let mut corners = [[0.0; 3]; 4];
                    for corner in 0..4 {
                        let vid = quads[quad_id * 4 + corner] as usize;
                        corners[corner] = if vid == vert_id {
                            cand
                        } else {
                            load_vec3(&verts, vid)
                        };
                    }
                    if compute_single_quad_min_jacobian(&corners) <= floor_sj {
                        ok = false;
                        break;
                    }
                }
                if ok {
                    store_vec3(&mut next_verts, vert_id, cand);
                }
            }
            verts = next_verts;
        }

        *out_verts = RustU64Buffer::from_f64_slice(&verts);
        0
    });
    result.unwrap_or(-1)
}

/// Exact Rust port of Stage 3 zero-offset lattice contraction inside `extract_true_primal_lattice_v5`.
#[no_mangle]
pub unsafe extern "C" fn rust_contract_primal_lattice(
    verts_ptr: *mut f64,
    num_verts: usize,
    tris_ptr: *const i64,
    num_tris: usize,
    origins_ptr: *const f64,
    norms_ptr: *const f64,
    qx_ptr: *const f64,
    qy_ptr: *const f64,
    creases_ptr: *const i64,
    num_creases: usize,
    dof_type_ptr: *const i64,
    corner_targets_ptr: *const f64,
    line_dirs_ptr: *const f64,
    patch_normals_ptr: *const f64,
    patch_offsets_ptr: *const f64,
    scale_h: f64,
    is_thin_shell: i32,
    out_live_tris: *mut RustU64Buffer,
    out_live_creases: *mut RustU64Buffer,
) -> i32 {
    let result = catch_unwind(|| {
        if out_live_tris.is_null() || out_live_creases.is_null() {
            return -1;
        }
        let verts = if num_verts > 0 {
            std::slice::from_raw_parts_mut(verts_ptr, num_verts * 3)
        } else {
            &mut []
        };
        let mut tris = if num_tris > 0 {
            std::slice::from_raw_parts(tris_ptr, num_tris * 3).to_vec()
        } else {
            Vec::new()
        };
        if num_tris == 0 || num_verts == 0 {
            *out_live_tris = RustU64Buffer::from_i64_slice(&tris);
            let empty_creases = if num_creases > 0 {
                std::slice::from_raw_parts(creases_ptr, num_creases * 2)
            } else {
                &[]
            };
            *out_live_creases = RustU64Buffer::from_i64_slice(empty_creases);
            return 0;
        }

        let origins = std::slice::from_raw_parts(origins_ptr, num_verts * 3);
        let norms = std::slice::from_raw_parts(norms_ptr, num_verts * 3);
        let qx = std::slice::from_raw_parts(qx_ptr, num_verts * 3);
        let qy = std::slice::from_raw_parts(qy_ptr, num_verts * 3);
        let dof_type = std::slice::from_raw_parts(dof_type_ptr, num_verts);
        let corner_targets = std::slice::from_raw_parts(corner_targets_ptr, num_verts * 3);
        let line_dirs = std::slice::from_raw_parts(line_dirs_ptr, num_verts * 3);
        let patch_normals = std::slice::from_raw_parts(patch_normals_ptr, num_verts * 3);
        let patch_offsets = std::slice::from_raw_parts(patch_offsets_ptr, num_verts);

        let raw_creases = if num_creases > 0 {
            std::slice::from_raw_parts(creases_ptr, num_creases * 2)
        } else {
            &[]
        };
        let mut crease_set: BTreeSet<u64> = BTreeSet::new();
        for index in 0..num_creases {
            let va = raw_creases[index * 2] as usize;
            let vb = raw_creases[index * 2 + 1] as usize;
            if va != vb {
                crease_set.insert(pack_edge_u64(va, vb));
            }
        }

        let mut tri_alive = vec![true; num_tris];
        let mut vert_alive = vec![true; num_verts];
        let mut vert_tris: Vec<Vec<usize>> = vec![Vec::with_capacity(8); num_verts];
        for tid in 0..num_tris {
            add_unique_usize(&mut vert_tris[tris[tid * 3] as usize], tid);
            add_unique_usize(&mut vert_tris[tris[tid * 3 + 1] as usize], tid);
            add_unique_usize(&mut vert_tris[tris[tid * 3 + 2] as usize], tid);
        }

        let inv_h = 1.0 / scale_h.max(1e-8);
        let min_check_area = (0.02 * scale_h * scale_h).max(1e-12);
        let mut seen_edges: BTreeSet<u64> = BTreeSet::new();
        let mut edge_pairs: Vec<(usize, usize)> = Vec::with_capacity(num_tris * 2);
        let mut zero_cands: Vec<(f64, usize, usize)> = Vec::with_capacity(num_tris);
        let mut shared_tris: Vec<usize> = Vec::with_capacity(4);
        let mut nbrs_keep: Vec<usize> = Vec::with_capacity(16);
        let mut nbrs_drop: Vec<usize> = Vec::with_capacity(16);
        let mut surviving_tids: Vec<usize> = Vec::with_capacity(24);

        for &max_mult in &[0.42_f64, 0.56, 0.72, 0.85] {
            seen_edges.clear();
            edge_pairs.clear();
            for tid in 0..num_tris {
                if !tri_alive[tid] {
                    continue;
                }
                let t0 = tris[tid * 3] as usize;
                let t1 = tris[tid * 3 + 1] as usize;
                let t2 = tris[tid * 3 + 2] as usize;
                for (va, vb) in [(t0, t1), (t1, t2), (t2, t0)] {
                    if va != vb {
                        let packed = pack_edge_u64(va, vb);
                        if seen_edges.insert(packed) {
                            edge_pairs.push(canonical_edge_key(va, vb));
                        }
                    }
                }
            }

            zero_cands.clear();
            let max_zero_dist = max_mult * scale_h;
            for &(va, vb) in &edge_pairs {
                let dof_a = dof_type[va];
                let dof_b = dof_type[vb];
                if dof_a == 0 && dof_b == 0 {
                    let ct_dist = vec3_norm(vec3_sub(
                        load_vec3(corner_targets, va),
                        load_vec3(corner_targets, vb),
                    ));
                    if ct_dist >= 0.45 * scale_h {
                        continue;
                    }
                }
                let norm_dot = vec3_dot(load_vec3(norms, va), load_vec3(norms, vb));
                let min_norm_dot = if is_thin_shell != 0 { 0.20 } else { 0.0 };
                if norm_dot < min_norm_dot {
                    continue;
                }
                let edge_packed = pack_edge_u64(va, vb);
                if norm_dot < 0.65 && !(crease_set.contains(&edge_packed) || dof_a <= 1 || dof_b <= 1) {
                    continue;
                }
                if dof_a == 1 && dof_b == 1 && !crease_set.contains(&edge_packed) {
                    if norm_dot < 0.25
                        || vec3_dot(load_vec3(line_dirs, va), load_vec3(line_dirs, vb)).abs() < 0.85
                    {
                        continue;
                    }
                }
                if dof_a == 2 && dof_b == 2 {
                    let pn_dot = vec3_dot(load_vec3(patch_normals, va), load_vec3(patch_normals, vb));
                    let offset_tol = (0.05 * scale_h).max(1e-4);
                    let sep_wall = is_thin_shell != 0 && (patch_offsets[va] - patch_offsets[vb]).abs() > offset_tol;
                    if pn_dot < 0.88 || sep_wall {
                        continue;
                    }
                }
                let disp = vec3_sub(load_vec3(origins, vb), load_vec3(origins, va));
                let dist_o = vec3_norm(disp);
                let step_x = (vec3_dot(disp, load_vec3(qx, va)) * inv_h).round();
                let step_y = (vec3_dot(disp, load_vec3(qy, va)) * inv_h).round();
                if step_x == 0.0 && step_y == 0.0 && dist_o <= max_zero_dist {
                    zero_cands.push((dist_o, va, vb));
                }
            }

            zero_cands.sort_by(|first, second| {
                first
                    .0
                    .total_cmp(&second.0)
                    .then_with(|| first.1.cmp(&second.1))
                    .then_with(|| first.2.cmp(&second.2))
            });

            for &(_, raw_u, raw_v) in &zero_cands {
                if !(vert_alive[raw_u] && vert_alive[raw_v]) {
                    continue;
                }
                shared_tris.clear();
                for &tid in &vert_tris[raw_u] {
                    if tri_alive[tid] && vert_tris[raw_v].contains(&tid) {
                        shared_tris.push(tid);
                    }
                }
                if shared_tris.len() != 2 {
                    continue;
                }
                let edge_key = pack_edge_u64(raw_u, raw_v);
                let is_crease = crease_set.contains(&edge_key);
                let dof_u = dof_type[raw_u];
                let dof_v = dof_type[raw_v];
                let bnd_u = is_boundary_vertex_tris(raw_u, &tris, &tri_alive, &vert_tris);
                let bnd_v = is_boundary_vertex_tris(raw_v, &tris, &tri_alive, &vert_tris);
                if dof_u == 0 && dof_v == 0 {
                    let ct_dist = vec3_norm(vec3_sub(
                        load_vec3(corner_targets, raw_u),
                        load_vec3(corner_targets, raw_v),
                    ));
                    if ct_dist >= 0.45 * scale_h {
                        continue;
                    }
                }
                let (keep_v, drop_v, bnd_keep, bnd_drop) = if bnd_u != bnd_v {
                    if bnd_u {
                        (raw_u, raw_v, true, false)
                    } else {
                        (raw_v, raw_u, true, false)
                    }
                } else if dof_u < dof_v {
                    (raw_u, raw_v, bnd_u, bnd_v)
                } else if dof_v < dof_u {
                    (raw_v, raw_u, bnd_v, bnd_u)
                } else if vert_tris[raw_u].len() >= vert_tris[raw_v].len() {
                    (raw_u, raw_v, bnd_u, bnd_v)
                } else {
                    (raw_v, raw_u, bnd_v, bnd_u)
                };
                if bnd_keep && !bnd_drop && dof_type[drop_v] == 0 {
                    continue;
                }

                let exec_norm_dot = vec3_dot(load_vec3(norms, keep_v), load_vec3(norms, drop_v));
                if exec_norm_dot < (if is_thin_shell != 0 { 0.20 } else { 0.0 }) {
                    continue;
                }
                if dof_type[drop_v] == 1 && dof_type[keep_v] == 1 && !is_crease {
                    if exec_norm_dot < 0.25
                        || vec3_dot(load_vec3(line_dirs, keep_v), load_vec3(line_dirs, drop_v)).abs() < 0.85
                    {
                        continue;
                    }
                }
                if dof_type[drop_v] == 2 && dof_type[keep_v] == 2 {
                    let pn_dot = vec3_dot(load_vec3(patch_normals, keep_v), load_vec3(patch_normals, drop_v));
                    let offset_tol = (0.05 * scale_h).max(1e-4);
                    let sep_wall = is_thin_shell != 0 && (patch_offsets[keep_v] - patch_offsets[drop_v]).abs() > offset_tol;
                    if pn_dot < 0.88 || sep_wall {
                        continue;
                    }
                }

                nbrs_keep.clear();
                for &tid in &vert_tris[keep_v] {
                    if tri_alive[tid] {
                        for corner in 0..3 {
                            let vid = tris[tid * 3 + corner] as usize;
                            if vid != keep_v {
                                add_unique_usize(&mut nbrs_keep, vid);
                            }
                        }
                    }
                }
                nbrs_drop.clear();
                for &tid in &vert_tris[drop_v] {
                    if tri_alive[tid] {
                        for corner in 0..3 {
                            let vid = tris[tid * 3 + corner] as usize;
                            if vid != drop_v {
                                add_unique_usize(&mut nbrs_drop, vid);
                            }
                        }
                    }
                }

                let mut common_count = 0usize;
                let mut union_count = nbrs_keep.len();
                for &vid in &nbrs_keep {
                    if vid == drop_v {
                        union_count = union_count.saturating_sub(1);
                    }
                }
                for &vid in &nbrs_drop {
                    if nbrs_keep.contains(&vid) {
                        common_count += 1;
                    } else if vid != keep_v {
                        union_count += 1;
                    }
                }
                if common_count != 2 || union_count > 14 {
                    continue;
                }
                if !tri_collapse_preserves_manifold_with_boundary(
                    keep_v,
                    drop_v,
                    bnd_keep,
                    bnd_drop,
                    &shared_tris,
                    &tris,
                    &tri_alive,
                    &vert_tris,
                ) {
                    continue;
                }

                let cand_pos = if dof_type[keep_v] == 0 {
                    load_vec3(corner_targets, keep_v)
                } else if dof_type[keep_v] == 1 {
                    load_vec3(origins, keep_v)
                } else if bnd_keep && !bnd_drop {
                    load_vec3(verts, keep_v)
                } else if dof_type[keep_v] == 2 {
                    let mid = vec3_scale(
                        vec3_add(load_vec3(origins, keep_v), load_vec3(origins, drop_v)),
                        0.5,
                    );
                    let pn = load_vec3(patch_normals, keep_v);
                    let plane_dist = vec3_dot(mid, pn) - patch_offsets[keep_v];
                    vec3_sub(mid, vec3_scale(pn, plane_dist))
                } else {
                    vec3_scale(
                        vec3_add(load_vec3(origins, keep_v), load_vec3(origins, drop_v)),
                        0.5,
                    )
                };

                {
                    surviving_tids.clear();
                    for &tid in &vert_tris[keep_v] {
                        if tri_alive[tid] && !shared_tris.contains(&tid) {
                            add_unique_usize(&mut surviving_tids, tid);
                        }
                    }
                    for &tid in &vert_tris[drop_v] {
                        if tri_alive[tid] && !shared_tris.contains(&tid) {
                            add_unique_usize(&mut surviving_tids, tid);
                        }
                    }
                    let mut flips_tri = false;
                    for &tid in &surviving_tids {
                        let tv0 = tris[tid * 3] as usize;
                        let tv1 = tris[tid * 3 + 1] as usize;
                        let tv2 = tris[tid * 3 + 2] as usize;
                        let p0 = load_vec3(verts, tv0);
                        let p1 = load_vec3(verts, tv1);
                        let p2 = load_vec3(verts, tv2);
                        let old_n = vec3_cross(vec3_sub(p1, p0), vec3_sub(p2, p0));
                        let old_len = vec3_norm(old_n);
                        if old_len <= min_check_area {
                            continue;
                        }
                        let q0 = if tv0 == keep_v || tv0 == drop_v { cand_pos } else { p0 };
                        let q1 = if tv1 == keep_v || tv1 == drop_v { cand_pos } else { p1 };
                        let q2 = if tv2 == keep_v || tv2 == drop_v { cand_pos } else { p2 };
                        let new_n = vec3_cross(vec3_sub(q1, q0), vec3_sub(q2, q0));
                        let new_len = vec3_norm(new_n);
                        if new_len <= 1e-12 {
                            flips_tri = true;
                            break;
                        }
                        let cosine = vec3_dot(old_n, new_n) / (old_len * new_len);
                        if cosine <= -0.35 {
                            flips_tri = true;
                            break;
                        }
                    }
                    if flips_tri {
                        continue;
                    }
                }

                store_vec3(verts, keep_v, cand_pos);
                vert_alive[drop_v] = false;
                for &tid in &shared_tris {
                    tri_alive[tid] = false;
                    for corner in 0..3 {
                        let vid = tris[tid * 3 + corner] as usize;
                        remove_usize(&mut vert_tris[vid], tid);
                    }
                }
                let drop_list = std::mem::take(&mut vert_tris[drop_v]);
                for tid in drop_list {
                    if !tri_alive[tid] {
                        continue;
                    }
                    for corner in 0..3 {
                        if tris[tid * 3 + corner] as usize == drop_v {
                            tris[tid * 3 + corner] = keep_v as i64;
                        }
                    }
                    add_unique_usize(&mut vert_tris[keep_v], tid);
                }
                crease_set.remove(&edge_key);
                for &nbr in &nbrs_drop {
                    if nbr == keep_v {
                        continue;
                    }
                    let old_ck = pack_edge_u64(drop_v, nbr);
                    if crease_set.remove(&old_ck) {
                        crease_set.insert(pack_edge_u64(keep_v, nbr));
                    }
                }
            }
        }

        let mut live_tris: Vec<i64> = Vec::with_capacity(num_tris * 3);
        for tid in 0..num_tris {
            if tri_alive[tid] {
                live_tris.push(tris[tid * 3]);
                live_tris.push(tris[tid * 3 + 1]);
                live_tris.push(tris[tid * 3 + 2]);
            }
        }
        let mut live_creases_pairs: Vec<(usize, usize)> = crease_set
            .iter()
            .map(|&packed| (((packed >> 32) as usize), ((packed & 0xFFFF_FFFF) as usize)))
            .collect();
        live_creases_pairs.sort_unstable();
        let mut flat_creases: Vec<i64> = Vec::with_capacity(live_creases_pairs.len() * 2);
        for (va, vb) in live_creases_pairs {
            flat_creases.push(va as i64);
            flat_creases.push(vb as i64);
        }

        *out_live_tris = RustU64Buffer::from_i64_slice(&live_tris);
        *out_live_creases = RustU64Buffer::from_i64_slice(&flat_creases);
        0
    });
    result.unwrap_or(-1)
}

fn taubin_polyline_2d(
    poly_pts: &[[f64; 2]],
    passes: usize,
    lambda_w: f64,
    mu_w: f64,
    closed_loop: bool,
) -> Vec<[f64; 2]> {
    let mut smoothed = poly_pts.to_vec();
    let count = smoothed.len();
    if count < 4 {
        return smoothed;
    }
    let start_point = if closed_loop { 0 } else { 1 };
    let end_point = if closed_loop { count } else { count - 1 };
    for _pass in 0..passes {
        for &step_weight in &[lambda_w, mu_w] {
            let mut updated = smoothed.clone();
            for point_index in start_point..end_point {
                let prev_point = (point_index + count - 1) % count;
                let next_point = (point_index + 1) % count;
                let mid_x = 0.5 * (smoothed[prev_point][0] + smoothed[next_point][0]);
                let mid_y = 0.5 * (smoothed[prev_point][1] + smoothed[next_point][1]);
                updated[point_index][0] =
                    smoothed[point_index][0] + step_weight * (mid_x - smoothed[point_index][0]);
                updated[point_index][1] =
                    smoothed[point_index][1] + step_weight * (mid_y - smoothed[point_index][1]);
            }
            smoothed = updated;
        }
    }
    smoothed
}

fn taubin_polyline_3d(
    poly_pts: &[[f64; 3]],
    passes: usize,
    lambda_w: f64,
    mu_w: f64,
    closed_loop: bool,
) -> Vec<[f64; 3]> {
    let mut smoothed = poly_pts.to_vec();
    let count = smoothed.len();
    if count < 4 {
        return smoothed;
    }
    let start_point = if closed_loop { 0 } else { 1 };
    let end_point = if closed_loop { count } else { count - 1 };
    for _pass in 0..passes {
        for &step_weight in &[lambda_w, mu_w] {
            let mut updated = smoothed.clone();
            for point_index in start_point..end_point {
                let prev_point = (point_index + count - 1) % count;
                let next_point = (point_index + 1) % count;
                for axis in 0..3 {
                    let mid = 0.5 * (smoothed[prev_point][axis] + smoothed[next_point][axis]);
                    updated[point_index][axis] = smoothed[point_index][axis]
                        + step_weight * (mid - smoothed[point_index][axis]);
                }
            }
            smoothed = updated;
        }
    }
    smoothed
}

fn taubin_polyline_1d(
    poly_vals: &[f64],
    passes: usize,
    lambda_w: f64,
    mu_w: f64,
    closed_loop: bool,
) -> Vec<f64> {
    let mut smoothed = poly_vals.to_vec();
    let count = smoothed.len();
    if count < 4 {
        return smoothed;
    }
    let start_point = if closed_loop { 0 } else { 1 };
    let end_point = if closed_loop { count } else { count - 1 };
    for _pass in 0..passes {
        for &step_weight in &[lambda_w, mu_w] {
            let mut updated = smoothed.clone();
            for point_index in start_point..end_point {
                let prev_point = (point_index + count - 1) % count;
                let next_point = (point_index + 1) % count;
                let mid = 0.5 * (smoothed[prev_point] + smoothed[next_point]);
                updated[point_index] = smoothed[point_index] + step_weight * (mid - smoothed[point_index]);
            }
            smoothed = updated;
        }
    }
    smoothed
}

fn sym_jacobi_3x3(mut matrix: [[f64; 3]; 3]) -> ([f64; 3], [[f64; 3]; 3]) {
    let mut vecs = [
        [1.0_f64, 0.0, 0.0],
        [0.0_f64, 1.0, 0.0],
        [0.0_f64, 0.0, 1.0],
    ];
    for _iter in 0..32 {
        let mut best_p = 0usize;
        let mut best_q = 1usize;
        let mut max_off = matrix[0][1].abs();
        for row_p in 0..3 {
            for col_q in (row_p + 1)..3 {
                let entry_abs = matrix[row_p][col_q].abs();
                if entry_abs > max_off {
                    max_off = entry_abs;
                    best_p = row_p;
                    best_q = col_q;
                }
            }
        }
        if max_off <= 1e-18 {
            break;
        }
        let app = matrix[best_p][best_p];
        let aqq = matrix[best_q][best_q];
        let apq = matrix[best_p][best_q];
        let tau = (aqq - app) / (2.0 * apq);
        let tangent = if tau >= 0.0 {
            1.0 / (tau + (1.0 + tau * tau).sqrt())
        } else {
            -1.0 / (-tau + (1.0 + tau * tau).sqrt())
        };
        let cos_t = 1.0 / (1.0 + tangent * tangent).sqrt();
        let sin_t = tangent * cos_t;

        matrix[best_p][best_p] = app - tangent * apq;
        matrix[best_q][best_q] = aqq + tangent * apq;
        matrix[best_p][best_q] = 0.0;
        matrix[best_q][best_p] = 0.0;

        for row_r in 0..3 {
            if row_r != best_p && row_r != best_q {
                let arp = matrix[row_r][best_p];
                let arq = matrix[row_r][best_q];
                matrix[row_r][best_p] = cos_t * arp - sin_t * arq;
                matrix[best_p][row_r] = matrix[row_r][best_p];
                matrix[row_r][best_q] = sin_t * arp + cos_t * arq;
                matrix[best_q][row_r] = matrix[row_r][best_q];
            }
        }
        for row_r in 0..3 {
            let vrp = vecs[row_r][best_p];
            let vrq = vecs[row_r][best_q];
            vecs[row_r][best_p] = cos_t * vrp - sin_t * vrq;
            vecs[row_r][best_q] = sin_t * vrp + cos_t * vrq;
        }
    }
    let evals = [matrix[0][0], matrix[1][1], matrix[2][2]];
    let mut order = [0usize, 1, 2];
    order.sort_by(|&first, &second| evals[second].total_cmp(&evals[first]));
    let sorted_evals = [evals[order[0]], evals[order[1]], evals[order[2]]];
    let mut sorted_vecs = [[0.0_f64; 3]; 3];
    for col in 0..3 {
        let src_col = order[col];
        for row in 0..3 {
            sorted_vecs[row][col] = vecs[row][src_col];
        }
    }
    (sorted_evals, sorted_vecs)
}

/// Deterministic Rust port of `_fair_curved_creases_v65` with Kasa arc fitting + shoulder blend.
#[no_mangle]
pub unsafe extern "C" fn rust_fair_curved_creases(
    verts_ptr: *const f64,
    num_verts: usize,
    curved_ridge_mask_ptr: *const u8,
    rim_plane_mask_ptr: *const u8,
    patch_normals_ptr: *const f64,
    patch_offsets_ptr: *const f64,
    ridge_prev_ptr: *const i64,
    ridge_next_ptr: *const i64,
    avg_edge_len: f64,
    bbox_diag: f64,
    out_verts: *mut RustU64Buffer,
) -> i32 {
    let result = catch_unwind(|| {
        if out_verts.is_null() {
            return -1;
        }
        let mut verts_out = if num_verts > 0 {
            std::slice::from_raw_parts(verts_ptr, num_verts * 3).to_vec()
        } else {
            Vec::new()
        };
        if num_verts == 0 {
            *out_verts = RustU64Buffer::from_f64_slice(&verts_out);
            return 0;
        }
        let curved_ridge_mask = std::slice::from_raw_parts(curved_ridge_mask_ptr, num_verts);
        let rim_plane_mask = std::slice::from_raw_parts(rim_plane_mask_ptr, num_verts);
        let patch_normals = std::slice::from_raw_parts(patch_normals_ptr, num_verts * 3);
        let patch_offsets = std::slice::from_raw_parts(patch_offsets_ptr, num_verts);
        let ridge_prev = std::slice::from_raw_parts(ridge_prev_ptr, num_verts);
        let ridge_next = std::slice::from_raw_parts(ridge_next_ptr, num_verts);

        if !curved_ridge_mask.iter().any(|&flag| flag != 0) {
            *out_verts = RustU64Buffer::from_f64_slice(&verts_out);
            return 0;
        }

        let mut adjacency: BTreeMap<usize, BTreeSet<usize>> = BTreeMap::new();
        for vert_id in 0..num_verts {
            if curved_ridge_mask[vert_id] == 0 {
                continue;
            }
            let prev_raw = ridge_prev[vert_id];
            if prev_raw >= 0 {
                let prev_v = prev_raw as usize;
                if prev_v < num_verts && prev_v != vert_id {
                    adjacency.entry(vert_id).or_default().insert(prev_v);
                    adjacency.entry(prev_v).or_default().insert(vert_id);
                }
            }
            let next_raw = ridge_next[vert_id];
            if next_raw >= 0 {
                let next_v = next_raw as usize;
                if next_v < num_verts && next_v != vert_id {
                    adjacency.entry(vert_id).or_default().insert(next_v);
                    adjacency.entry(next_v).or_default().insert(vert_id);
                }
            }
        }

        if adjacency.is_empty() {
            *out_verts = RustU64Buffer::from_f64_slice(&verts_out);
            return 0;
        }

        let cos_sharp_bend = 45.0_f64.to_radians().cos();
        let mut split_stop = vec![false; num_verts];
        for (&vert_id, nbrs) in &adjacency {
            if curved_ridge_mask[vert_id] == 0 || nbrs.len() != 2 {
                split_stop[vert_id] = true;
                continue;
            }
            let mut nbr_iter = nbrs.iter().copied();
            let nbr_a = nbr_iter.next().unwrap();
            let nbr_b = nbr_iter.next().unwrap();
            let pos_v = load_vec3(&verts_out, vert_id);
            let vec_in = vec3_sub(pos_v, load_vec3(&verts_out, nbr_a));
            let vec_out = vec3_sub(load_vec3(&verts_out, nbr_b), pos_v);
            let len_in = vec3_norm(vec_in);
            let len_out = vec3_norm(vec_out);
            if len_in <= 1e-12 || len_out <= 1e-12 {
                split_stop[vert_id] = true;
            } else if vec3_dot(vec_in, vec_out) / (len_in * len_out) < cos_sharp_bend {
                split_stop[vert_id] = true;
            }
        }

        let mut visited_edges: BTreeSet<u64> = BTreeSet::new();
        let mut chains: Vec<(Vec<usize>, bool)> = Vec::new();

        for (&start_v, first_nbrs) in &adjacency {
            if !split_stop[start_v] {
                continue;
            }
            for &first_nbr in first_nbrs {
                if curved_ridge_mask[first_nbr] == 0 {
                    continue;
                }
                let ek0 = pack_edge_u64(start_v, first_nbr);
                if !visited_edges.insert(ek0) {
                    continue;
                }
                let mut chain = vec![start_v, first_nbr];
                let mut prev_v = start_v;
                let mut cur_v = first_nbr;
                while !split_stop[cur_v] {
                    let Some(cur_nbrs) = adjacency.get(&cur_v) else {
                        break;
                    };
                    let Some(&nxt) = cur_nbrs.iter().find(|&&cand| cand != prev_v) else {
                        break;
                    };
                    let edge_key = pack_edge_u64(cur_v, nxt);
                    if !visited_edges.insert(edge_key) {
                        break;
                    }
                    chain.push(nxt);
                    prev_v = cur_v;
                    cur_v = nxt;
                    if cur_v == start_v {
                        break;
                    }
                }
                chains.push((chain, false));
            }
        }

        for (&start_v, first_nbrs) in &adjacency {
            if split_stop[start_v] {
                continue;
            }
            for &first_nbr in first_nbrs {
                let ek0 = pack_edge_u64(start_v, first_nbr);
                if !visited_edges.insert(ek0) {
                    continue;
                }
                let mut chain = vec![start_v, first_nbr];
                let mut prev_v = start_v;
                let mut cur_v = first_nbr;
                let mut is_closed = false;
                loop {
                    let Some(cur_nbrs) = adjacency.get(&cur_v) else {
                        break;
                    };
                    let Some(&nxt) = cur_nbrs.iter().find(|&&cand| cand != prev_v) else {
                        break;
                    };
                    let edge_key = pack_edge_u64(cur_v, nxt);
                    if !visited_edges.insert(edge_key) {
                        is_closed = nxt == start_v;
                        break;
                    }
                    if nxt == start_v {
                        is_closed = true;
                        break;
                    }
                    chain.push(nxt);
                    prev_v = cur_v;
                    cur_v = nxt;
                }
                chains.push((chain, is_closed));
            }
        }

        for (chain, is_closed) in chains {
            let chain_len = chain.len();
            if chain_len < 4 {
                continue;
            }
            let interior_slice = if is_closed {
                &chain[..]
            } else {
                &chain[1..(chain_len - 1)]
            };
            if interior_slice.is_empty() {
                continue;
            }
            let orig_pts: Vec<[f64; 3]> = chain
                .iter()
                .map(|&vid| load_vec3(&verts_out, vid))
                .collect();

            let all_rim_plane = interior_slice.iter().all(|&vid| rim_plane_mask[vid] != 0);
            let mut same_plane = false;
            let mut ref_norm = load_vec3(patch_normals, interior_slice[0]);
            let ref_off = patch_offsets[interior_slice[0]];
            let ref_len = vec3_norm(ref_norm);
            if all_rim_plane && ref_len > 0.5 {
                ref_norm = vec3_scale(ref_norm, 1.0 / ref_len);
                same_plane = true;
                for &vid in interior_slice {
                    let cand_n = load_vec3(patch_normals, vid);
                    let cand_len = vec3_norm(cand_n);
                    if cand_len <= 0.5 {
                        same_plane = false;
                        break;
                    }
                    let cand_unit = vec3_scale(cand_n, 1.0 / cand_len);
                    let sign_val = if vec3_dot(cand_unit, ref_norm) >= 0.0 {
                        1.0
                    } else {
                        -1.0
                    };
                    if vec3_dot(cand_unit, ref_norm) * sign_val <= 0.995 {
                        same_plane = false;
                        break;
                    }
                    if (sign_val * patch_offsets[vid] - ref_off).abs() >= 0.01 * bbox_diag {
                        same_plane = false;
                        break;
                    }
                }
            }

            if same_plane {
                let seed = if ref_norm[0].abs() < 0.8 {
                    [1.0, 0.0, 0.0]
                } else {
                    [0.0, 1.0, 0.0]
                };
                let raw_u = vec3_cross(ref_norm, seed);
                let u_axis = vec3_scale(raw_u, 1.0 / vec3_norm(raw_u).max(1e-12));
                let raw_v = vec3_cross(ref_norm, u_axis);
                let v_axis = vec3_scale(raw_v, 1.0 / vec3_norm(raw_v).max(1e-12));

                let mut pts_2d: Vec<[f64; 2]> = Vec::with_capacity(chain_len);
                for &pt3 in &orig_pts {
                    pts_2d.push([vec3_dot(pt3, u_axis), vec3_dot(pt3, v_axis)]);
                }

                let mut target_2d_opt: Option<Vec<[f64; 2]>> = None;
                let mut max_move = 0.25 * avg_edge_len;
                let taubin_fallback = taubin_polyline_2d(&pts_2d, 4, 0.45, -0.47, is_closed);

                if !is_closed && chain_len >= 5 {
                    let mut sum_x = 0.0;
                    let mut sum_y = 0.0;
                    for pt in &pts_2d {
                        sum_x += pt[0];
                        sum_y += pt[1];
                    }
                    let cx0 = sum_x / (chain_len as f64);
                    let cy0 = sum_y / (chain_len as f64);
                    let mut ata = [[0.0_f64; 3]; 3];
                    let mut atb = [0.0_f64; 3];
                    for pt in &pts_2d {
                        let sx = pt[0] - cx0;
                        let sy = pt[1] - cy0;
                        let row = [2.0 * sx, 2.0 * sy, 1.0];
                        let rhs_val = sx * sx + sy * sy;
                        for r in 0..3 {
                            atb[r] += row[r] * rhs_val;
                            for c in 0..3 {
                                ata[r][c] += row[r] * row[c];
                            }
                        }
                    }
                    let (evals, evecs) = sym_jacobi_3x3(ata);
                    if evals[0] > 1e-24 && evals[2] > 0.0 && (evals[2] / evals[0]).sqrt() > 1e-4 {
                        let mut sol = [0.0_f64; 3];
                        for col in 0..3 {
                            let proj = evecs[0][col] * atb[0]
                                + evecs[1][col] * atb[1]
                                + evecs[2][col] * atb[2];
                            let scale = proj / evals[col];
                            sol[0] += scale * evecs[0][col];
                            sol[1] += scale * evecs[1][col];
                            sol[2] += scale * evecs[2][col];
                        }
                        let radius_sq = sol[2] + sol[0] * sol[0] + sol[1] * sol[1];
                        if radius_sq > 0.0 {
                            let radius = radius_sq.sqrt();
                            let center_x = cx0 + sol[0];
                            let center_y = cy0 + sol[1];
                            if radius >= 1.5 * avg_edge_len && radius <= 2.5 * bbox_diag {
                                let mut radial_res: Vec<f64> = Vec::with_capacity(chain_len);
                                let mut thetas: Vec<f64> = Vec::with_capacity(chain_len);
                                for pt in &pts_2d {
                                    let dx = pt[0] - center_x;
                                    let dy = pt[1] - center_y;
                                    let dist_r = (dx * dx + dy * dy).sqrt();
                                    radial_res.push((dist_r - radius).abs());
                                    thetas.push(dy.atan2(dx));
                                }
                                for point_index in 1..chain_len {
                                    let mut diff = thetas[point_index] - thetas[point_index - 1];
                                    while diff > PI {
                                        diff -= 2.0 * PI;
                                    }
                                    while diff < -PI {
                                        diff += 2.0 * PI;
                                    }
                                    thetas[point_index] = thetas[point_index - 1] + diff;
                                }
                                let all_inc = thetas.windows(2).all(|pair| (pair[1] - pair[0]) > 1e-4);
                                let all_dec = thetas.windows(2).all(|pair| (pair[1] - pair[0]) < -1e-4);
                                let sweep_deg = (thetas[chain_len - 1] - thetas[0]).abs().to_degrees();
                                let max_res = radial_res.iter().copied().fold(0.0_f64, f64::max);
                                radial_res.sort_by(|first, second| first.total_cmp(second));
                                let med_res = if chain_len % 2 == 1 {
                                    radial_res[chain_len / 2]
                                } else {
                                    0.5 * (radial_res[chain_len / 2 - 1] + radial_res[chain_len / 2])
                                };
                                if (all_inc || all_dec)
                                    && (30.0..=330.0).contains(&sweep_deg)
                                    && max_res <= 0.42 * avg_edge_len
                                    && med_res <= 0.18 * avg_edge_len
                                {
                                    let smooth_thetas =
                                        taubin_polyline_1d(&thetas, 2, 0.45, -0.47, false);
                                    let mut arc_pts: Vec<[f64; 2]> = Vec::with_capacity(chain_len);
                                    for local_pos in 0..chain_len {
                                        let theta = smooth_thetas[local_pos];
                                        let px = center_x + radius * theta.cos();
                                        let py = center_y + radius * theta.sin();
                                        arc_pts.push([px, py]);
                                    }
                                    target_2d_opt = Some(arc_pts);
                                    max_move = 0.35 * avg_edge_len;
                                }
                            }
                        }
                    }
                }

                let target_2d = target_2d_opt.unwrap_or(taubin_fallback);
                let start_i = if is_closed { 0 } else { 1 };
                let end_i = if is_closed { chain_len } else { chain_len - 1 };
                for local_i in start_i..end_i {
                    let vid = chain[local_i];
                    let lifted = vec3_add(
                        vec3_scale(ref_norm, ref_off),
                        vec3_add(
                            vec3_scale(u_axis, target_2d[local_i][0]),
                            vec3_scale(v_axis, target_2d[local_i][1]),
                        ),
                    );
                    let cur_pt = load_vec3(&verts_out, vid);
                    let mut disp = vec3_sub(lifted, cur_pt);
                    let disp_len = vec3_norm(disp);
                    if disp_len > max_move {
                        disp = vec3_scale(disp, max_move / disp_len);
                    }
                    let cand_raw = vec3_add(cur_pt, disp);
                    let plane_res = vec3_dot(cand_raw, ref_norm) - ref_off;
                    let cand_pt = vec3_sub(cand_raw, vec3_scale(ref_norm, plane_res));
                    store_vec3(&mut verts_out, vid, cand_pt);
                }
            } else {
                let faired_3d = taubin_polyline_3d(&orig_pts, 3, 0.40, -0.42, is_closed);
                let max_move = 0.20 * avg_edge_len;
                let start_i = if is_closed { 0 } else { 1 };
                let end_i = if is_closed { chain_len } else { chain_len - 1 };
                for local_i in start_i..end_i {
                    let vid = chain[local_i];
                    let cur_pt = load_vec3(&verts_out, vid);
                    let mut disp = vec3_sub(faired_3d[local_i], cur_pt);
                    let disp_len = vec3_norm(disp);
                    if disp_len > max_move {
                        disp = vec3_scale(disp, max_move / disp_len);
                    }
                    store_vec3(&mut verts_out, vid, vec3_add(cur_pt, disp));
                }
            }
        }

        *out_verts = RustU64Buffer::from_f64_slice(&verts_out);
        0
    });
    result.unwrap_or(-1)
}

/// Deterministic Rust port of quad planar patch dent absorption, seam absorption, and 2-plane seam collection.
#[no_mangle]
pub unsafe extern "C" fn rust_label_planar_quad_patches(
    verts_ptr: *const f64,
    num_verts: usize,
    quads_ptr: *const i64,
    num_quads: usize,
    init_quad_patch_ptr: *const i64,
    q_norms_ptr: *const f64,
    q_cents_ptr: *const f64,
    q_cross_ptr: *const f64,
    p_normals_ptr: *const f64,
    p_offsets_ptr: *const f64,
    bb_min_ptr: *const f64,
    bb_max_ptr: *const f64,
    num_patches: usize,
    vert_dist_mat_ptr: *const f64,
    quad_max_vdist_ptr: *const f64,
    dist_mat_ptr: *const f64,
    creases_ptr: *const i64,
    num_creases: usize,
    absorb_dist_tol: f64,
    absorb_box_pad: f64,
    cos_seam: f64,
    out_quad_patch_ids: *mut RustU64Buffer,
    out_patch_boundary_edges: *mut RustU64Buffer,
) -> i32 {
    let result = catch_unwind(|| {
        if out_quad_patch_ids.is_null() || out_patch_boundary_edges.is_null() {
            return -1;
        }
        let mut quad_patch_id = if num_quads > 0 {
            std::slice::from_raw_parts(init_quad_patch_ptr, num_quads).to_vec()
        } else {
            Vec::new()
        };
        if num_quads == 0 || num_verts == 0 || num_patches == 0 {
            *out_quad_patch_ids = RustU64Buffer::from_i64_slice(&quad_patch_id);
            *out_patch_boundary_edges = RustU64Buffer::empty();
            return 0;
        }

        let verts = std::slice::from_raw_parts(verts_ptr, num_verts * 3);
        let quads = std::slice::from_raw_parts(quads_ptr, num_quads * 4);
        let q_norms = std::slice::from_raw_parts(q_norms_ptr, num_quads * 3);
        let q_cents = std::slice::from_raw_parts(q_cents_ptr, num_quads * 3);
        let q_cross = std::slice::from_raw_parts(q_cross_ptr, num_quads * 3);
        let p_normals = std::slice::from_raw_parts(p_normals_ptr, num_patches * 3);
        let p_offsets = std::slice::from_raw_parts(p_offsets_ptr, num_patches);
        let bb_min = std::slice::from_raw_parts(bb_min_ptr, num_patches * 3);
        let bb_max = std::slice::from_raw_parts(bb_max_ptr, num_patches * 3);
        let vert_dist_mat = std::slice::from_raw_parts(vert_dist_mat_ptr, num_verts * num_patches);
        let quad_max_vdist = std::slice::from_raw_parts(quad_max_vdist_ptr, num_quads * num_patches);
        let dist_mat = std::slice::from_raw_parts(dist_mat_ptr, num_quads * num_patches);

        let raw_creases = if num_creases > 0 {
            std::slice::from_raw_parts(creases_ptr, num_creases * 2)
        } else {
            &[]
        };
        let mut crease_edge_set: BTreeSet<u64> = BTreeSet::new();
        for edge_index in 0..num_creases {
            let va = raw_creases[edge_index * 2];
            let vb = raw_creases[edge_index * 2 + 1];
            if va >= 0 && vb >= 0 && va != vb {
                crease_edge_set.insert(pack_edge_u64(va as usize, vb as usize));
            }
        }

        let mut edge_quads: BTreeMap<u64, Vec<usize>> = BTreeMap::new();
        for qid in 0..num_quads {
            for ck in 0..4 {
                let va = quads[qid * 4 + ck] as usize;
                let vb = quads[qid * 4 + ((ck + 1) % 4)] as usize;
                edge_quads.entry(pack_edge_u64(va, vb)).or_default().push(qid);
            }
        }

        let mut quad_nbrs: Vec<Vec<usize>> = vec![Vec::with_capacity(4); num_quads];
        let mut quad_smooth_nbrs: Vec<Vec<usize>> = vec![Vec::with_capacity(4); num_quads];
        for (&edge_key, inc_q) in &edge_quads {
            if inc_q.len() == 2 {
                let qa = inc_q[0];
                let qb = inc_q[1];
                quad_nbrs[qa].push(qb);
                quad_nbrs[qb].push(qa);
                if !crease_edge_set.contains(&edge_key) {
                    quad_smooth_nbrs[qa].push(qb);
                    quad_smooth_nbrs[qb].push(qa);
                }
            }
        }

        // Absorb small unlabeled wall dent islands bounded primarily by one planar patch.
        let mut visited_unlabeled = vec![false; num_quads];
        let mut queue: VecDeque<usize> = VecDeque::with_capacity(32);
        for seed_q in 0..num_quads {
            if quad_patch_id[seed_q] >= 0 || visited_unlabeled[seed_q] {
                continue;
            }
            visited_unlabeled[seed_q] = true;
            queue.clear();
            queue.push_back(seed_q);
            let mut comp: Vec<usize> = vec![seed_q];
            while let Some(cur_q) = queue.pop_front() {
                for &nbr_q in &quad_nbrs[cur_q] {
                    if quad_patch_id[nbr_q] < 0 && !visited_unlabeled[nbr_q] {
                        visited_unlabeled[nbr_q] = true;
                        queue.push_back(nbr_q);
                        comp.push(nbr_q);
                    }
                }
            }
            if comp.len() > 24 {
                continue;
            }
            let mut bnd_total = 0usize;
            let mut pid_counts: BTreeMap<i64, usize> = BTreeMap::new();
            for &qid in &comp {
                for &nbr_q in &quad_nbrs[qid] {
                    let npid = quad_patch_id[nbr_q];
                    if npid >= 0 {
                        bnd_total += 1;
                        *pid_counts.entry(npid).or_insert(0) += 1;
                    }
                }
            }
            if bnd_total == 0 {
                continue;
            }
            let mut dom_p = -1_i64;
            let mut dom_cnt = 0usize;
            for (patch_id, cnt) in pid_counts {
                if cnt > dom_cnt {
                    dom_cnt = cnt;
                    dom_p = patch_id;
                }
            }
            if dom_p < 0 || (dom_cnt as f64) < 0.75 * (bnd_total as f64) {
                continue;
            }
            let dom_usize = dom_p as usize;
            let mut comp_verts: Vec<usize> = Vec::with_capacity(comp.len() * 4);
            let mut max_comp_vdist = 0.0_f64;
            let mut mean_comp_align = 0.0_f64;
            let pnorm = load_vec3(p_normals, dom_usize);
            for &qid in &comp {
                let qn = load_vec3(q_norms, qid);
                mean_comp_align += vec3_dot(qn, pnorm).abs();
                for ck in 0..4 {
                    comp_verts.push(quads[qid * 4 + ck] as usize);
                }
            }
            mean_comp_align /= comp.len() as f64;
            comp_verts.sort_unstable();
            comp_verts.dedup();
            let bmin = load_vec3(bb_min, dom_usize);
            let bmax = load_vec3(bb_max, dom_usize);
            let mut in_dom_box = true;
            for &vid in &comp_verts {
                let vd = vert_dist_mat[vid * num_patches + dom_usize];
                if vd > max_comp_vdist {
                    max_comp_vdist = vd;
                }
                let pt = load_vec3(verts, vid);
                for axis in 0..3 {
                    if pt[axis] < bmin[axis] - absorb_box_pad || pt[axis] > bmax[axis] + absorb_box_pad {
                        in_dom_box = false;
                    }
                }
            }
            if max_comp_vdist <= absorb_dist_tol && mean_comp_align >= 0.68 && in_dom_box {
                for &qid in &comp {
                    quad_patch_id[qid] = dom_p;
                }
            }
        }

        // Two majority-vote passes to clean isolated 1-quad wall dimples.
        for _vote_pass in 0..2 {
            let mut next_labels = quad_patch_id.clone();
            for qid in 0..num_quads {
                if quad_patch_id[qid] >= 0 {
                    continue;
                }
                let mut nbr_total = 0usize;
                let mut counts: BTreeMap<i64, usize> = BTreeMap::new();
                for &nbr_q in &quad_nbrs[qid] {
                    let npid = quad_patch_id[nbr_q];
                    if npid >= 0 {
                        nbr_total += 1;
                        *counts.entry(npid).or_insert(0) += 1;
                    }
                }
                if nbr_total < 3 {
                    continue;
                }
                let mut dom_p = -1_i64;
                let mut dom_cnt = 0usize;
                for (patch_id, cnt) in counts {
                    if cnt > dom_cnt {
                        dom_cnt = cnt;
                        dom_p = patch_id;
                    }
                }
                if dom_p < 0 || dom_cnt < 3 {
                    continue;
                }
                let dom_usize = dom_p as usize;
                let align = vec3_dot(load_vec3(q_norms, qid), load_vec3(p_normals, dom_usize)).abs();
                if quad_max_vdist[qid * num_patches + dom_usize] <= absorb_dist_tol && align >= 0.68 {
                    next_labels[qid] = dom_p;
                }
            }
            quad_patch_id = next_labels;
        }

        // Seam-edge quad absorption (final fine mesh only).
        if num_quads >= 1400 {
            let seam_dist_tol = 0.45 * absorb_dist_tol;
            let seam_vert_tol = 0.60 * absorb_dist_tol;
            let mut next_seam_labels = quad_patch_id.clone();
            for quad_index in 0..num_quads {
                if quad_patch_id[quad_index] >= 0 {
                    continue;
                }
                let mut smooth_patches: Vec<i64> = Vec::with_capacity(4);
                for &nbr_q in &quad_smooth_nbrs[quad_index] {
                    let npid = quad_patch_id[nbr_q];
                    if npid >= 0 {
                        smooth_patches.push(npid);
                    }
                }
                if smooth_patches.len() < 2 {
                    continue;
                }
                let first_smooth = smooth_patches[0];
                if !smooth_patches.iter().all(|&patch_id| patch_id == first_smooth) {
                    continue;
                }
                let mut all_distinct_ok = true;
                for &nbr_q in &quad_nbrs[quad_index] {
                    let npid = quad_patch_id[nbr_q];
                    if npid >= 0 && npid != first_smooth {
                        all_distinct_ok = false;
                        break;
                    }
                }
                if !all_distinct_ok {
                    continue;
                }
                let best_patch_usize = first_smooth as usize;
                let wall_normal = load_vec3(p_normals, best_patch_usize);
                let qn = load_vec3(q_norms, quad_index);
                if vec3_dot(qn, wall_normal).abs() < 0.95 {
                    continue;
                }
                if dist_mat[quad_index * num_patches + best_patch_usize] > seam_dist_tol {
                    continue;
                }
                if quad_max_vdist[quad_index * num_patches + best_patch_usize] > seam_vert_tol {
                    continue;
                }
                let q_cent = load_vec3(q_cents, quad_index);
                let bmin = load_vec3(bb_min, best_patch_usize);
                let bmax = load_vec3(bb_max, best_patch_usize);
                let mut in_seam_box = true;
                for axis in 0..3 {
                    if q_cent[axis] < bmin[axis] - absorb_box_pad || q_cent[axis] > bmax[axis] + absorb_box_pad {
                        in_seam_box = false;
                        break;
                    }
                }
                if !in_seam_box {
                    continue;
                }
                let mut mean_nbr_raw = [0.0_f64; 3];
                let mut same_cnt = 0usize;
                for &nbr_q in &quad_smooth_nbrs[quad_index] {
                    if quad_patch_id[nbr_q] == first_smooth {
                        mean_nbr_raw = vec3_add(mean_nbr_raw, load_vec3(q_norms, nbr_q));
                        same_cnt += 1;
                    }
                }
                if same_cnt == 0 {
                    continue;
                }
                let mean_nbr_len = vec3_norm(mean_nbr_raw);
                if mean_nbr_len <= 1e-12 {
                    continue;
                }
                let mean_nbr_norm = vec3_scale(mean_nbr_raw, 1.0 / mean_nbr_len);
                if vec3_dot(qn, mean_nbr_norm) < 0.95 {
                    continue;
                }
                let wall_offset = p_offsets[best_patch_usize];
                let mut proj_pts = [[0.0_f64; 3]; 4];
                for corner in 0..4 {
                    let pt = load_vec3(verts, quads[quad_index * 4 + corner] as usize);
                    let d_plane = vec3_dot(pt, wall_normal) - wall_offset;
                    proj_pts[corner] = vec3_sub(pt, vec3_scale(wall_normal, d_plane));
                }
                let proj_cross = vec3_cross(
                    vec3_sub(proj_pts[2], proj_pts[0]),
                    vec3_sub(proj_pts[3], proj_pts[1]),
                );
                let proj_cross_len = vec3_norm(proj_cross);
                let orig_cross_len = vec3_norm(load_vec3(q_cross, quad_index)).max(1e-12);
                if proj_cross_len < 0.50 * orig_cross_len {
                    continue;
                }
                let proj_unit = vec3_scale(proj_cross, 1.0 / proj_cross_len);
                if vec3_dot(proj_unit, mean_nbr_norm) < 0.85 {
                    continue;
                }
                next_seam_labels[quad_index] = first_smooth;
            }
            quad_patch_id = next_seam_labels;
        }

        // Collect clean 2-plane seam edges between non-coplanar labeled quad patches.
        let mut boundary_records: Vec<i64> = Vec::new();
        for (&edge_key, inc_q) in &edge_quads {
            if inc_q.len() != 2 {
                continue;
            }
            let pa = quad_patch_id[inc_q[0]];
            let pb = quad_patch_id[inc_q[1]];
            if pa >= 0 && pb >= 0 && pa != pb {
                let dot_val = vec3_dot(
                    load_vec3(p_normals, pa as usize),
                    load_vec3(p_normals, pb as usize),
                )
                .abs();
                if dot_val <= cos_seam {
                    let va = (edge_key >> 32) as i64;
                    let vb = (edge_key & 0xFFFF_FFFF) as i64;
                    boundary_records.push(va);
                    boundary_records.push(vb);
                    boundary_records.push(pa.min(pb));
                    boundary_records.push(pa.max(pb));
                }
            }
        }

        *out_quad_patch_ids = RustU64Buffer::from_i64_slice(&quad_patch_id);
        *out_patch_boundary_edges = RustU64Buffer::from_i64_slice(&boundary_records);
        0
    });
    result.unwrap_or(-1)
}

/// Smooth quad vertices via deterministic bilateral face-normal filtering and Sun (2007) fitting.
#[no_mangle]
pub unsafe extern "C" fn rust_bilateral_quad_fairing(
    verts_ptr: *const f64,
    num_verts: usize,
    quads_ptr: *const i64,
    num_quads: usize,
    smooth_mask_ptr: *const u8,
    normal_iters: usize,
    vertex_iters: usize,
    sigma_normal: f64,
    max_shift: f64,
    out_points: *mut RustU64Buffer,
) -> i32 {
    let kernel_status = catch_unwind(|| {
        if out_points.is_null() {
            return -1;
        }
        let coords_len = num_verts * 3;
        if num_verts == 0 || num_quads == 0 {
            let empty_coords = if verts_ptr.is_null() || coords_len == 0 {
                Vec::new()
            } else {
                std::slice::from_raw_parts(verts_ptr, coords_len).to_vec()
            };
            *out_points = RustU64Buffer::from_f64_slice(&empty_coords);
            return 0;
        }
        if verts_ptr.is_null() || quads_ptr.is_null() || smooth_mask_ptr.is_null() {
            return -1;
        }

        let anchor_verts = std::slice::from_raw_parts(verts_ptr, coords_len);
        let quads_flat = std::slice::from_raw_parts(quads_ptr, num_quads * 4);
        let smooth_mask = std::slice::from_raw_parts(smooth_mask_ptr, num_verts);

        let safe_normal_iters = normal_iters.clamp(1, 32);
        let safe_vertex_iters = vertex_iters.clamp(1, 32);
        let safe_sigma_n_sq = sigma_normal.max(1e-4).powi(2);
        let safe_max_shift = max_shift.max(0.0);

        let mut edge_to_quads: BTreeMap<(usize, usize), Vec<usize>> = BTreeMap::new();
        let mut vertex_faces: Vec<Vec<usize>> = vec![Vec::new(); num_verts];
        let mut quad_normals: Vec<[f64; 3]> = vec![[0.0_f64; 3]; num_quads];

        for quad_num in 0..num_quads {
            let base_offset = quad_num * 4;
            let corners = [
                quads_flat[base_offset] as usize,
                quads_flat[base_offset + 1] as usize,
                quads_flat[base_offset + 2] as usize,
                quads_flat[base_offset + 3] as usize,
            ];
            for corner_step in 0..4 {
                let first_vert = corners[corner_step];
                let second_vert = corners[(corner_step + 1) % 4];
                if first_vert < num_verts {
                    add_unique_usize(&mut vertex_faces[first_vert], quad_num);
                }
                if first_vert < num_verts && second_vert < num_verts && first_vert != second_vert {
                    let edge_pair = if first_vert < second_vert {
                        (first_vert, second_vert)
                    } else {
                        (second_vert, first_vert)
                    };
                    edge_to_quads.entry(edge_pair).or_default().push(quad_num);
                }
            }
            if corners.iter().all(|&corner_vert| corner_vert < num_verts) {
                let corner_a = load_vec3(anchor_verts, corners[0]);
                let corner_b = load_vec3(anchor_verts, corners[1]);
                let corner_c = load_vec3(anchor_verts, corners[2]);
                let corner_d = load_vec3(anchor_verts, corners[3]);
                let raw_cross = vec3_cross(vec3_sub(corner_c, corner_a), vec3_sub(corner_d, corner_b));
                let cross_len = vec3_norm(raw_cross);
                if cross_len > 1e-12 {
                    quad_normals[quad_num] = vec3_scale(raw_cross, 1.0 / cross_len);
                }
            }
        }

        let mut face_neighbors: Vec<Vec<usize>> = vec![Vec::new(); num_quads];
        for (_edge_key, incident_quads) in &edge_to_quads {
            if incident_quads.len() == 2 {
                let quad_first = incident_quads[0];
                let quad_second = incident_quads[1];
                if quad_first != quad_second {
                    add_unique_usize(&mut face_neighbors[quad_first], quad_second);
                    add_unique_usize(&mut face_neighbors[quad_second], quad_first);
                }
            }
        }

        for _pass_step in 0..safe_normal_iters {
            let mut next_normals = quad_normals.clone();
            for quad_num in 0..num_quads {
                let current_norm = quad_normals[quad_num];
                if vec3_norm(current_norm) <= 1e-12 {
                    continue;
                }
                let mut accum_norm = current_norm;
                for &neighbor_quad in &face_neighbors[quad_num] {
                    let neighbor_norm = quad_normals[neighbor_quad];
                    if vec3_norm(neighbor_norm) <= 1e-12 {
                        continue;
                    }
                    let diff_norm = vec3_sub(current_norm, neighbor_norm);
                    let diff_sq = vec3_dot(diff_norm, diff_norm);
                    let weight_norm = (-diff_sq / safe_sigma_n_sq).exp();
                    accum_norm = vec3_add(accum_norm, vec3_scale(neighbor_norm, weight_norm));
                }
                let accum_len = vec3_norm(accum_norm);
                if accum_len > 1e-12 {
                    next_normals[quad_num] = vec3_scale(accum_norm, 1.0 / accum_len);
                }
            }
            quad_normals = next_normals;
        }

        let mut current_verts = anchor_verts.to_vec();
        let mut quad_centers: Vec<[f64; 3]> = vec![[0.0_f64; 3]; num_quads];
        for _vertex_step in 0..safe_vertex_iters {
            for quad_num in 0..num_quads {
                let base_offset = quad_num * 4;
                let corner_a = quads_flat[base_offset] as usize;
                let corner_b = quads_flat[base_offset + 1] as usize;
                let corner_c = quads_flat[base_offset + 2] as usize;
                let corner_d = quads_flat[base_offset + 3] as usize;
                if corner_a < num_verts && corner_b < num_verts && corner_c < num_verts && corner_d < num_verts {
                    let point_a = load_vec3(&current_verts, corner_a);
                    let point_b = load_vec3(&current_verts, corner_b);
                    let point_c = load_vec3(&current_verts, corner_c);
                    let point_d = load_vec3(&current_verts, corner_d);
                    quad_centers[quad_num] = [
                        0.25 * (point_a[0] + point_b[0] + point_c[0] + point_d[0]),
                        0.25 * (point_a[1] + point_b[1] + point_c[1] + point_d[1]),
                        0.25 * (point_a[2] + point_b[2] + point_c[2] + point_d[2]),
                    ];
                }
            }

            let mut next_verts = current_verts.clone();
            for vert_num in 0..num_verts {
                if smooth_mask[vert_num] == 0 || vertex_faces[vert_num].is_empty() {
                    continue;
                }
                let current_pos = load_vec3(&current_verts, vert_num);
                let mut sum_step = [0.0_f64; 3];
                for &incident_quad in &vertex_faces[vert_num] {
                    let target_norm = quad_normals[incident_quad];
                    let center_offset = vec3_sub(quad_centers[incident_quad], current_pos);
                    let normal_proj = vec3_dot(center_offset, target_norm);
                    sum_step = vec3_add(sum_step, vec3_scale(target_norm, normal_proj));
                }
                let inv_face_count = 1.0 / (vertex_faces[vert_num].len() as f64);
                let mut candidate_pos = vec3_add(current_pos, vec3_scale(sum_step, inv_face_count));
                let anchor_pos = load_vec3(anchor_verts, vert_num);
                let disp_vec = vec3_sub(candidate_pos, anchor_pos);
                let disp_len = vec3_norm(disp_vec);
                if disp_len > safe_max_shift && disp_len > 1e-18 {
                    candidate_pos = vec3_add(anchor_pos, vec3_scale(disp_vec, safe_max_shift / disp_len));
                }
                store_vec3(&mut next_verts, vert_num, candidate_pos);
            }
            current_verts = next_verts;
        }

        *out_points = RustU64Buffer::from_f64_slice(&current_verts);
        0
    });
    kernel_status.unwrap_or(-1)
}


#[cfg(test)]
mod tests {
    use super::*;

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
    fn contract_primal_lattice_rejects_opposing_sheets_and_contracts_coplanar() {
        let base_verts: [f64; 12] = [
            0.0, 0.0, 0.0,
            0.1, 0.0, 0.0,
            0.05, 0.5, 0.0,
            0.05, -0.5, 0.0,
        ];
        let tris: [i64; 6] = [0, 1, 2, 1, 0, 3];
        let origins = base_verts;
        let qx: [f64; 12] = [1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0];
        let qy: [f64; 12] = [0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0];
        let corners = base_verts;
        let line_dirs: [f64; 12] = [1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0];
        let dofs_planar = [2_i64, 2, 3, 3];

        // Case 1: opposing planar patch normals (+Z vs -Z) must NOT contract.
        let mut v1 = base_verts;
        let norms_pos: [f64; 12] = [0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0];
        let pnorms_opp: [f64; 12] = [0.0, 0.0, 1.0, 0.0, 0.0, -1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0];
        let poff_same = [0.0_f64; 4];
        let mut out_t1 = RustU64Buffer::empty();
        let mut out_c1 = RustU64Buffer::empty();
        let st1 = unsafe {
            rust_contract_primal_lattice(
                v1.as_mut_ptr(), 4, tris.as_ptr(), 2, origins.as_ptr(), norms_pos.as_ptr(),
                qx.as_ptr(), qy.as_ptr(), std::ptr::null(), 0, dofs_planar.as_ptr(),
                corners.as_ptr(), line_dirs.as_ptr(), pnorms_opp.as_ptr(), poff_same.as_ptr(),
                1.0, 1, &mut out_t1, &mut out_c1,
            )
        };
        assert_eq!(st1, 0);
        let kept1 = unsafe { unpack_i64_buf(out_t1) };
        unsafe { crate::quad_retopo_free_u64_buffer(out_c1); }
        assert_eq!(kept1.len(), 6, "opposing planar patch normals must not contract");

        // Case 2: same planar normal but separated parallel wall offsets must NOT contract.
        let mut v2 = base_verts;
        let poff_sep = [0.0_f64, 0.25, 0.0, 0.0];
        let mut out_t2 = RustU64Buffer::empty();
        let mut out_c2 = RustU64Buffer::empty();
        let st2 = unsafe {
            rust_contract_primal_lattice(
                v2.as_mut_ptr(), 4, tris.as_ptr(), 2, origins.as_ptr(), norms_pos.as_ptr(),
                qx.as_ptr(), qy.as_ptr(), std::ptr::null(), 0, dofs_planar.as_ptr(),
                corners.as_ptr(), line_dirs.as_ptr(), norms_pos.as_ptr(), poff_sep.as_ptr(),
                1.0, 1, &mut out_t2, &mut out_c2,
            )
        };
        assert_eq!(st2, 0);
        let kept2 = unsafe { unpack_i64_buf(out_t2) };
        unsafe { crate::quad_retopo_free_u64_buffer(out_c2); }
        assert_eq!(kept2.len(), 6, "offset parallel walls must not contract");

        // Case 3: dof==1 parallel line_dirs on opposite sides (opposite vertex normals) must NOT contract.
        let mut v3 = base_verts;
        let dofs_ridge = [1_i64, 1, 3, 3];
        let norms_opp: [f64; 12] = [0.0, 0.0, 1.0, 0.0, 0.0, -1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0];
        let mut out_t3 = RustU64Buffer::empty();
        let mut out_c3 = RustU64Buffer::empty();
        let st3 = unsafe {
            rust_contract_primal_lattice(
                v3.as_mut_ptr(), 4, tris.as_ptr(), 2, origins.as_ptr(), norms_opp.as_ptr(),
                qx.as_ptr(), qy.as_ptr(), std::ptr::null(), 0, dofs_ridge.as_ptr(),
                corners.as_ptr(), line_dirs.as_ptr(), norms_pos.as_ptr(), poff_same.as_ptr(),
                1.0, 1, &mut out_t3, &mut out_c3,
            )
        };
        assert_eq!(st3, 0);
        let kept3 = unsafe { unpack_i64_buf(out_t3) };
        unsafe { crate::quad_retopo_free_u64_buffer(out_c3); }
        assert_eq!(kept3.len(), 6, "opposing dof==1 ridges must not contract");

        // Case 4: valid coplanar same-sheet edge MUST contract (2 tris -> 0 tris).
        let mut v4 = base_verts;
        let mut out_t4 = RustU64Buffer::empty();
        let mut out_c4 = RustU64Buffer::empty();
        let st4 = unsafe {
            rust_contract_primal_lattice(
                v4.as_mut_ptr(), 4, tris.as_ptr(), 2, origins.as_ptr(), norms_pos.as_ptr(),
                qx.as_ptr(), qy.as_ptr(), std::ptr::null(), 0, dofs_planar.as_ptr(),
                corners.as_ptr(), line_dirs.as_ptr(), norms_pos.as_ptr(), poff_same.as_ptr(),
                1.0, 1, &mut out_t4, &mut out_c4,
            )
        };
        assert_eq!(st4, 0);
        let kept4 = unsafe { unpack_i64_buf(out_t4) };
        unsafe { crate::quad_retopo_free_u64_buffer(out_c4); }
        assert_eq!(kept4.len(), 0, "valid coplanar same-sheet edge must contract");

        // Case 5: open 4-tri strip where (1,4) connects two boundary vertices must NOT pinch/contract.
        let mut strip_v: [f64; 18] = [
            0.0, 0.0, 0.0,
            1.0, 0.0, 0.0,
            2.0, 0.0, 0.0,
            0.0, 0.1, 0.0,
            1.0, 0.1, 0.0,
            2.0, 0.1, 0.0,
        ];
        let strip_t: [i64; 12] = [0, 1, 4, 0, 4, 3, 1, 2, 5, 1, 5, 4];
        let strip_o = strip_v;
        let strip_n: [f64; 18] = [
            0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0,
            0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0,
        ];
        let strip_qx: [f64; 18] = [
            1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0,
            1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0,
        ];
        let strip_qy: [f64; 18] = [
            0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0,
            0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0,
        ];
        let strip_dofs = [3_i64; 6];
        let strip_ld = [0.0_f64; 18];
        let strip_po = [0.0_f64; 6];
        let mut out_t5 = RustU64Buffer::empty();
        let mut out_c5 = RustU64Buffer::empty();
        let st5 = unsafe {
            rust_contract_primal_lattice(
                strip_v.as_mut_ptr(), 6, strip_t.as_ptr(), 4, strip_o.as_ptr(), strip_n.as_ptr(),
                strip_qx.as_ptr(), strip_qy.as_ptr(), std::ptr::null(), 0, strip_dofs.as_ptr(),
                strip_o.as_ptr(), strip_ld.as_ptr(), strip_n.as_ptr(), strip_po.as_ptr(),
                1.0, 0, &mut out_t5, &mut out_c5,
            )
        };
        assert_eq!(st5, 0);
        let kept5 = unsafe { unpack_i64_buf(out_t5) };
        unsafe { crate::quad_retopo_free_u64_buffer(out_c5); }
        assert_eq!(kept5.len(), 12, "interior edge bridging two boundary vertices must not contract");
    }
}
