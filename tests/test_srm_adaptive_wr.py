#!/usr/bin/env python3
"""Check adaptive READ/WRITE acceptance, SQ geometry and completion identity.

The production validator, byte accounting and opcode helpers are compiled with
ASAN/UBSAN. Public verbs and WQE types are extracted from this checkout; no NIC,
provider installation or configured build directory is required.
"""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

from test_srm_large_mapping import extract

ROOT = Path(__file__).resolve().parents[1]


def main():
    qp = (ROOT / "providers/mlx5/qp.c").read_text()
    verbs = (ROOT / "libibverbs/verbs.h").read_text()
    dv = (ROOT / "providers/mlx5/mlx5dv.h").read_text()
    wqe = (ROOT / "providers/mlx5/wqe.h").read_text()
    declarations = []
    for source, names in (
        (verbs, ("enum ibv_wr_opcode", "enum ibv_wc_opcode", "enum ibv_send_flags",
                 "union ibv_gid", "struct ibv_mw_bind_info", "struct ibv_sge",
                 "struct ibv_send_wr")),
        (dv, ("struct mlx5_wqe_ctrl_seg", "struct mlx5_wqe_data_seg",
              "struct mlx5_wqe_raddr_seg")),
        (wqe, ("struct mlx5_wqe_xrc_seg",)),
    ):
        declarations.extend(extract(source, "^" + name + r"\s*\{", True)
                            for name in names)
    helpers = "\n".join(extract(
        qp, r"^static(?: inline)? (?:int|uint32_t|enum ibv_wc_opcode)\s+" + name +
        r"\([^;]*?\)\s*\{") for name in (
            "mlx5_srm_adaptive_validate_wr", "mlx5_srm_wr_data_bytes",
            "mlx5_srm_wc_opcode"))

    post = extract(qp, r"^static inline int _mlx5_post_send\([^;]*?\)\s*\{")
    # Reject before shared reservation and before queuing a completion. An
    # invalid WR must not leave a hole that blocks other QPs on the shared SQ.
    validation = post.index("mlx5_srm_adaptive_validate_wr(")
    assert validation < post.index("srm_reserve_wqe_nonblocking(")
    assert validation < post.index("mlx5_srm_ensure_completion_space(")
    assert re.search(r"if \(qp->srm_adaptive &&\s*\(err = "
                     r"mlx5_srm_adaptive_validate_wr", post)
    before_reserve = post[validation:post.index("srm_reserve_wqe_nonblocking(")]
    assert re.search(r"if \(bad_wr\)\s*\*bad_wr = wr;\s*goto out;", before_reserve)

    with tempfile.TemporaryDirectory(prefix="srm-adaptive-wr-") as directory:
        temp = Path(directory)
        (temp / "wr_types.inc").write_text("\n".join(declarations))
        (temp / "wr_helpers.inc").write_text(helpers)
        command = shlex.split(os.environ.get("CC", "cc")) + [
            "-std=gnu11", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g",
            "-I", str(temp), str(ROOT / "tests/srm_adaptive_wr_harness.c"),
            "-o", str(temp / "test-wr"),
        ]
        subprocess.run(command, check=True)
        subprocess.run([str(temp / "test-wr")], check=True)


if __name__ == "__main__":
    main()
