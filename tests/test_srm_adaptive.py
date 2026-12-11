#!/usr/bin/env python3
"""Exercise actual provider migration/reservation/DB helpers without RDMA."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
from test_srm_large_mapping import extract

ROOT = Path(__file__).resolve().parents[1]
qp = (ROOT / 'providers/mlx5/qp.c').read_text()
header = (ROOT / 'providers/mlx5/mlx5.h').read_text()
abi = (ROOT / 'kernel-headers/rdma/mlx5-abi.h').read_text()
verbs = (ROOT / 'providers/mlx5/verbs.c').read_text()
functions = '\n'.join(extract(qp, r'^static (?:inline )?(?:int|void|uint32_t) ' + name + r'\([^;]*?\)\s*\{') for name in (
    'mlx5_srm_adaptive_target', 'mlx5_srm_adaptive_predecessor_ready',
    'mlx5_srm_adaptive_route', 'mlx5_srm_adaptive_lock_route',
    'mlx5_srm_adaptive_publish', 'mlx5_srm_adaptive_gate',
    'srm_reserve_wqe_nonblocking', 'mlx5_srm_adaptive_commit_db'))
mappers = '\n'.join(extract(verbs, r'^(?:static )?(?:int|void) ' + name + r'\([^;]*?\)\s*\{') for name in (
    'mlx5_srm_release_mapping', 'mlx5_srm_acquire_mapping',
    'mlx5_srm_map_adaptive_directory', 'mlx5_srm_acquire_adaptive_mapping', 'mlx5_srm_release_mappings'))
types = '\n'.join([
    extract(abi, r'^struct mlx5_ib_modify_qp_resp\s*\{', True),
    extract(abi, r'^struct mlx5_srm_adaptive_directory\s*\{', True),
    extract(abi, r'^enum mlx5_ib_modify_qp_resp_mask\s*\{', True),
    extract(header, r'^struct mlx5_sq_ctrl_page\s*\{', True),
    extract(header, r'^struct mlx5_srm_mapping_bundle\s*\{', True),
    extract(header, r'^struct mlx5_srm_peer_catalog\s*\{', True),
    extract(header, r'^static inline struct mlx5_srm_mapping_bundle \*mlx5_srm_catalog_lane\([^;]*?\)\s*\{'),
])
# Guard the integration point: speculative helper scans must not consume bytes.
body = extract(qp, r'^static inline void srm_try_direct_user_db\([^;]*?\)\s*\{')
assert body.index('if (require_full_prefix && sent != claimed)') < body.index('mlx5_srm_adaptive_commit_db(') < body.index('srm_direct_ring_db(')
assert body.index('mlx5_srm_adaptive_gate(') < body.index('sent++;') < body.index('mlx5_srm_adaptive_commit_db(')
# The migration wait must precede every completion allocation and target
# reservation. Failure is unlocked by the helper, without a second unlock.
post = extract(qp, r'^static inline int _mlx5_post_send\([^;]*?\)\s*\{')
assert post.index('mlx5_srm_adaptive_lock_route(qp)') < post.index('mlx5_srm_ensure_completion_space(qp)') < post.index('srm_reserve_wqe_nonblocking(')
error = post[post.index('if (unlikely(qp->srm_adaptive && err))'):post.index('next_fence = qp->fm_cache;')]
assert 'mlx5_spin_unlock' not in error
assert '*bad_wr = wr;' in error and 'return err;' in error
with tempfile.TemporaryDirectory(prefix='srm-adaptive-provider-') as d:
    out = Path(d)
    (out / 'types.inc').write_text(types)
    (out / 'helpers.inc').write_text(functions)
    (out / 'mappers.inc').write_text(mappers)
    command = shlex.split(os.environ.get('CC', 'cc')) + [
        '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-pthread',
        '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-g',
        '-I', str(out), str(ROOT / 'tests/srm_adaptive_harness.c'),
        '-o', str(out / 'test')]
    subprocess.run(command, check=True)
    subprocess.run([str(out / 'test')], check=True)
