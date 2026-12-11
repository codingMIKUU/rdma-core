#include <assert.h>
#include <errno.h>
#include <linux/types.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wr_types.inc"
#include "wr_helpers.inc"

static const enum ibv_wr_opcode supported[] = {
    IBV_WR_SEND, IBV_WR_SEND_WITH_IMM, IBV_WR_RDMA_WRITE,
    IBV_WR_RDMA_WRITE_WITH_IMM, IBV_WR_RDMA_READ,
};

static void test_supported_operations(void)
{
    struct ibv_sge sge = {.addr=0x12340000, .length=262144, .lkey=77};
    for (size_t i=0; i<sizeof(supported)/sizeof(supported[0]); ++i) {
        struct ibv_send_wr wr = {.wr_id=UINT64_C(0x123456789), .sg_list=&sge,
            .num_sge=1, .opcode=supported[i], .send_flags=IBV_SEND_SIGNALED};
        wr.wr.rdma.remote_addr=UINT64_C(0xabcdef123456);
        wr.wr.rdma.rkey=0x87654321;
        wr.imm_data=0x12345678;
        struct ibv_send_wr before=wr;
        assert(!mlx5_srm_adaptive_validate_wr(&wr, 2));
        assert(mlx5_srm_wr_data_bytes(&wr)==262144);
        enum ibv_wc_opcode expected = supported[i]==IBV_WR_RDMA_READ ?
            IBV_WC_RDMA_READ : (supported[i]==IBV_WR_RDMA_WRITE ||
            supported[i]==IBV_WR_RDMA_WRITE_WITH_IMM) ? IBV_WC_RDMA_WRITE : IBV_WC_SEND;
        assert(mlx5_srm_wc_opcode(wr.opcode)==expected);
        assert(!memcmp(&wr, &before, sizeof(wr)));
        /* Payload length does not change the size of a pointer data segment. */
        sge.length=64;
        assert(!mlx5_srm_adaptive_validate_wr(&wr, 2));
        assert(mlx5_srm_wr_data_bytes(&wr)==64);
        sge.length=262144;
        wr.send_flags |= IBV_SEND_FENCE;
        assert(!mlx5_srm_adaptive_validate_wr(&wr, 2));
        wr.send_flags |= IBV_SEND_INLINE;
        assert(mlx5_srm_adaptive_validate_wr(&wr, 2)==EOPNOTSUPP);
        wr.send_flags=0; wr.num_sge=0; wr.sg_list=NULL;
        assert(!mlx5_srm_adaptive_validate_wr(&wr, 0));
        assert(mlx5_srm_wr_data_bytes(&wr)==0);
    }
}

static void test_physical_geometry(void)
{
    _Static_assert(sizeof(struct mlx5_wqe_ctrl_seg)==16, "control segment");
    _Static_assert(sizeof(struct mlx5_wqe_xrc_seg)==16, "XRC segment");
    _Static_assert(sizeof(struct mlx5_wqe_raddr_seg)==16, "remote address segment");
    _Static_assert(sizeof(struct mlx5_wqe_data_seg)==16, "data segment");
    struct ibv_sge sge[8] = {0};
    for (size_t op=0; op<sizeof(supported)/sizeof(supported[0]); ++op) {
        struct ibv_send_wr wr={.sg_list=sge, .num_sge=8, .opcode=supported[op]};
        for (unsigned mask=0; mask<256; ++mask) {
            unsigned nonzero=0, bytes=0;
            for (unsigned i=0; i<8; ++i) {
                sge[i].length=(mask & (1U<<i)) ? i+1 : 0;
                nonzero += sge[i].length != 0;
                bytes += sge[i].length;
            }
            size_t physical=sizeof(struct mlx5_wqe_ctrl_seg) +
                sizeof(struct mlx5_wqe_xrc_seg) + nonzero*sizeof(struct mlx5_wqe_data_seg);
            if (wr.opcode==IBV_WR_RDMA_READ || wr.opcode==IBV_WR_RDMA_WRITE ||
                wr.opcode==IBV_WR_RDMA_WRITE_WITH_IMM)
                physical += sizeof(struct mlx5_wqe_raddr_seg);
            int ret=mlx5_srm_adaptive_validate_wr(&wr, 8);
            assert(ret==(physical<=64 ? 0 : EOPNOTSUPP));
            assert(mlx5_srm_wr_data_bytes(&wr)==bytes);
        }
        /* Zero-length elements cannot bypass the advertised verbs SGE cap. */
        memset(sge, 0, sizeof(sge));
        assert(mlx5_srm_adaptive_validate_wr(&wr, 7)==ENOMEM);
    }
}

static void test_rejected_requests(void)
{
    struct ibv_sge sge[3]={{.length=1},{.length=1},{.length=1}};
    struct ibv_send_wr wr={.sg_list=sge, .num_sge=1, .opcode=IBV_WR_RDMA_WRITE};
    wr.num_sge=-1;
    assert(mlx5_srm_adaptive_validate_wr(&wr, 2)==EINVAL);
    wr.num_sge=1; wr.sg_list=NULL;
    assert(mlx5_srm_adaptive_validate_wr(&wr, 2)==EINVAL);
    wr.sg_list=sge;
    assert(mlx5_srm_adaptive_validate_wr(&wr, 0)==ENOMEM);
    const enum ibv_wr_opcode rejected[]={IBV_WR_ATOMIC_CMP_AND_SWP,
        IBV_WR_ATOMIC_FETCH_AND_ADD, IBV_WR_BIND_MW, IBV_WR_LOCAL_INV,
        IBV_WR_SEND_WITH_INV, IBV_WR_TSO, (enum ibv_wr_opcode)-1,
        (enum ibv_wr_opcode)999};
    for (size_t i=0; i<sizeof(rejected)/sizeof(rejected[0]); ++i) {
        wr.opcode=rejected[i];
        assert(mlx5_srm_adaptive_validate_wr(&wr, 2)==EOPNOTSUPP);
    }
    /* The first extra nonempty SGE must be rejected before reserving a slot. */
    wr.opcode=IBV_WR_RDMA_WRITE; wr.num_sge=2;
    assert(mlx5_srm_adaptive_validate_wr(&wr, 2)==EOPNOTSUPP);
    wr.opcode=IBV_WR_RDMA_READ;
    assert(mlx5_srm_adaptive_validate_wr(&wr, 2)==EOPNOTSUPP);
    wr.opcode=IBV_WR_SEND; wr.num_sge=3;
    assert(mlx5_srm_adaptive_validate_wr(&wr, 3)==EOPNOTSUPP);
    wr.num_sge=2;
    sge[0].length=UINT32_MAX; sge[1].length=1;
    assert(!mlx5_srm_adaptive_validate_wr(&wr, 2));
    assert(mlx5_srm_wr_data_bytes(&wr)==UINT32_MAX);
}

int main(void)
{
    test_supported_operations();
    test_physical_geometry();
    test_rejected_requests();
    puts("adaptive READ/WRITE validation, WQE geometry and completion metadata: PASS");
    return 0;
}
