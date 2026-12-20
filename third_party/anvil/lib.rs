// CodePawl Anvil, AGPL-3.0-only. Android subset adapted 2026-12-20. See NOTICE.
//! Native zero-dependency FFI and rlib accelerator kernels for Anvil (AGPL-3.0-only / Commercial).

pub mod quad_ops;
pub mod spatial;

/// 8-byte aligned heap buffer owned by Rust and freed cleanly from Python.
#[repr(C)]
pub struct RustU64Buffer {
    pub ptr: *mut u64,
    pub len: usize,
    pub cap: usize,
}

impl RustU64Buffer {
    pub fn empty() -> Self {
        Self {
            ptr: std::ptr::null_mut(),
            len: 0,
            cap: 0,
        }
    }

    pub fn from_vec_u64(mut values: Vec<u64>) -> Self {
        let length = values.len();
        let capacity = values.capacity();
        let raw_ptr = if capacity == 0 {
            std::ptr::null_mut()
        } else {
            values.as_mut_ptr()
        };
        std::mem::forget(values);
        Self {
            ptr: raw_ptr,
            len: length,
            cap: capacity,
        }
    }

    pub fn from_f64_slice(values: &[f64]) -> Self {
        let mut packed: Vec<u64> = Vec::with_capacity(values.len());
        for &number in values {
            packed.push(number.to_bits());
        }
        Self::from_vec_u64(packed)
    }

    pub fn from_i64_slice(values: &[i64]) -> Self {
        let mut packed: Vec<u64> = Vec::with_capacity(values.len());
        for &number in values {
            packed.push(number as u64);
        }
        Self::from_vec_u64(packed)
    }
}

/// Free a buffer returned by any `rust_*` kernel.
#[no_mangle]
pub unsafe extern "C" fn quad_retopo_free_u64_buffer(buffer: RustU64Buffer) {
    if !buffer.ptr.is_null() && buffer.cap > 0 {
        let _ = Vec::from_raw_parts(buffer.ptr, buffer.len, buffer.cap);
    }
}

#[inline]
pub(crate) fn canonical_edge_key(vertex_a: usize, vertex_b: usize) -> (usize, usize) {
    if vertex_a < vertex_b {
        (vertex_a, vertex_b)
    } else {
        (vertex_b, vertex_a)
    }
}

#[inline]
pub(crate) fn pack_edge_u64(vertex_a: usize, vertex_b: usize) -> u64 {
    let (low_vertex, high_vertex) = canonical_edge_key(vertex_a, vertex_b);
    ((low_vertex as u64) << 32) | (high_vertex as u64 & 0xFFFF_FFFF)
}

#[inline]
pub(crate) fn pack_directed_u64(vertex_a: usize, vertex_b: usize) -> u64 {
    ((vertex_a as u64) << 32) | (vertex_b as u64 & 0xFFFF_FFFF)
}

#[inline]
pub(crate) fn vec3_sub(first: [f64; 3], second: [f64; 3]) -> [f64; 3] {
    [first[0] - second[0], first[1] - second[1], first[2] - second[2]]
}

#[inline]
pub(crate) fn vec3_add(first: [f64; 3], second: [f64; 3]) -> [f64; 3] {
    [first[0] + second[0], first[1] + second[1], first[2] + second[2]]
}

#[inline]
pub(crate) fn vec3_scale(vector: [f64; 3], scalar: f64) -> [f64; 3] {
    [vector[0] * scalar, vector[1] * scalar, vector[2] * scalar]
}

#[inline]
pub(crate) fn vec3_dot(first: [f64; 3], second: [f64; 3]) -> f64 {
    first[0] * second[0] + first[1] * second[1] + first[2] * second[2]
}

#[inline]
pub(crate) fn vec3_cross(first: [f64; 3], second: [f64; 3]) -> [f64; 3] {
    [
        first[1] * second[2] - first[2] * second[1],
        first[2] * second[0] - first[0] * second[2],
        first[0] * second[1] - first[1] * second[0],
    ]
}

#[inline]
pub(crate) fn vec3_norm_sq(vector: [f64; 3]) -> f64 {
    vec3_dot(vector, vector)
}

#[inline]
pub(crate) fn vec3_norm(vector: [f64; 3]) -> f64 {
    vec3_norm_sq(vector).sqrt()
}

#[inline]
pub(crate) fn load_vec3(flat_coords: &[f64], vertex_index: usize) -> [f64; 3] {
    let base_offset = vertex_index * 3;
    [
        flat_coords[base_offset],
        flat_coords[base_offset + 1],
        flat_coords[base_offset + 2],
    ]
}

#[inline]
pub(crate) fn store_vec3(flat_coords: &mut [f64], vertex_index: usize, value: [f64; 3]) {
    let base_offset = vertex_index * 3;
    flat_coords[base_offset] = value[0];
    flat_coords[base_offset + 1] = value[1];
    flat_coords[base_offset + 2] = value[2];
}

/// Return true if `vertex_id` is incident to any boundary edge (count == 1 in live triangles).
pub(crate) fn is_boundary_vertex_tris(
    vertex_id: usize,
    tris: &[i64],
    tri_alive: &[bool],
    vert_tris: &[Vec<usize>],
) -> bool {
    let mut nbr_counts: Vec<(usize, usize)> = Vec::with_capacity(12);
    for &tri_id in &vert_tris[vertex_id] {
        if !tri_alive[tri_id] {
            continue;
        }
        for corner in 0..3 {
            let nbr_id = tris[tri_id * 3 + corner] as usize;
            if nbr_id == vertex_id {
                continue;
            }
            if let Some(entry) = nbr_counts.iter_mut().find(|item| item.0 == nbr_id) {
                entry.1 += 1;
            } else {
                nbr_counts.push((nbr_id, 1));
            }
        }
    }
    nbr_counts.iter().any(|&(_, count)| count == 1)
}

/// Verify collapsing `drop_v -> keep_v` across `shared_tris` preserves a single 2-manifold fan and boundary degree.
pub(crate) fn tri_collapse_preserves_manifold_with_boundary(
    keep_v: usize,
    drop_v: usize,
    bnd_keep: bool,
    bnd_drop: bool,
    shared_tris: &[usize],
    tris: &[i64],
    tri_alive: &[bool],
    vert_tris: &[Vec<usize>],
) -> bool {
    let mut surviving_tris: Vec<[usize; 3]> = Vec::with_capacity(16);
    for &src_v in &[keep_v, drop_v] {
        for &tri_id in &vert_tris[src_v] {
            if !tri_alive[tri_id] || shared_tris.contains(&tri_id) {
                continue;
            }
            let raw_t0 = tris[tri_id * 3] as usize;
            let raw_t1 = tris[tri_id * 3 + 1] as usize;
            let raw_t2 = tris[tri_id * 3 + 2] as usize;
            let mut remapped = [
                if raw_t0 == drop_v { keep_v } else { raw_t0 },
                if raw_t1 == drop_v { keep_v } else { raw_t1 },
                if raw_t2 == drop_v { keep_v } else { raw_t2 },
            ];
            if remapped[0] == remapped[1] || remapped[1] == remapped[2] || remapped[2] == remapped[0] {
                return false;
            }
            remapped.sort_unstable();
            if surviving_tris.contains(&remapped) {
                return false;
            }
            surviving_tris.push(remapped);
        }
    }

    if surviving_tris.is_empty() {
        return true;
    }
    if bnd_keep && bnd_drop {
        return false;
    }

    for &tri_id in shared_tris {
        for corner in 0..3 {
            let opp_v = tris[tri_id * 3 + corner] as usize;
            if opp_v == keep_v || opp_v == drop_v {
                continue;
            }
            let has_other_tri = vert_tris[opp_v]
                .iter()
                .any(|&other_tid| tri_alive[other_tid] && !shared_tris.contains(&other_tid));
            if !has_other_tri {
                return false;
            }
        }
    }

    let num_surv = surviving_tris.len();
    let mut spoke_tris: Vec<(usize, Vec<usize>)> = Vec::with_capacity(16);
    for (local_idx, &tri_sorted) in surviving_tris.iter().enumerate() {
        for &vid in &tri_sorted {
            if vid == keep_v {
                continue;
            }
            if let Some(entry) = spoke_tris.iter_mut().find(|item| item.0 == vid) {
                entry.1.push(local_idx);
            } else {
                spoke_tris.push((vid, vec![local_idx]));
            }
        }
    }

    let mut bnd_spokes = 0usize;
    for (_, inc_local) in &spoke_tris {
        if inc_local.len() > 2 {
            return false;
        }
        if inc_local.len() == 1 {
            bnd_spokes += 1;
        }
    }
    if bnd_spokes != 0 && bnd_spokes != 2 {
        return false;
    }

    let mut visited = vec![false; num_surv];
    let mut stack = Vec::with_capacity(num_surv);
    visited[0] = true;
    stack.push(0usize);
    let mut visited_count = 1usize;
    while let Some(cur_idx) = stack.pop() {
        for &vid in &surviving_tris[cur_idx] {
            if vid == keep_v {
                continue;
            }
            if let Some((_, inc_local)) = spoke_tris.iter().find(|item| item.0 == vid) {
                for &nbr_idx in inc_local {
                    if !visited[nbr_idx] {
                        visited[nbr_idx] = true;
                        visited_count += 1;
                        stack.push(nbr_idx);
                    }
                }
            }
        }
    }
    visited_count == num_surv
}
