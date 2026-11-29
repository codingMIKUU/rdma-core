#include <assert.h>
#include <errno.h>
#include <linux/types.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define MLX5_SRM_ADAPTIVE_MAX_LANES 64U
#define MLX5_SRM_ADAPTIVE_ABI 0x41445102U
#define MLX5_QP_FLAGS_HOLLOW_ORDERED 1
#define MLX5_WQE_CTRL_CQ_UPDATE 8
#include "types.inc"

struct test_wq {
    void *qend, *wrid;
    uint32_t wqe_cnt, wqe_shift, max_post, max_gs, qp_state_max_gs;
};
struct mlx5_context {
    pthread_mutex_t srm_mapping_mutex;
    struct mlx5_srm_mapping_bundle *srm_mapping_bundles;
    struct mlx5_srm_mapping_bundle *srm_adaptive_lanes[64];
    uint32_t srm_adaptive_lane_count;
    void *srm_ctrl_map;
    size_t srm_ctrl_map_len;
    struct { struct { int cmd_fd; } context; } ibv_ctx;
};
struct test_ibv_qp { struct mlx5_context *context; };
#define to_mctx(x) (x)
struct mlx5_qp {
    struct test_ibv_qp *ibv_qp;
    struct mlx5_srm_mapping_bundle *srm_mapping, *srm_large_mapping;
    void *sq_mmap_buf, *sq_start, *srm_large_sq_mmap_buf, *srm_large_sq_start;
    size_t sq_mmap_len, srm_large_sq_mmap_len;
    struct mlx5_sq_ctrl_page *sq_ctrl, *srm_large_sq_ctrl;
    uint64_t *sq_publish_token, *srm_large_sq_publish_token;
    uint32_t sq_publish_depth, srm_large_sq_publish_depth;
    uint32_t sq_ctrl_slot_idx, srm_large_sq_ctrl_slot_idx;
    uint32_t sq_metadata_cnt, srm_large_sq_metadata_cnt;
    uint32_t srm_large_msg_threshold, srm_kernel_qpn, usr_rc_cnt, flags;
    bool hollow_rc, sender_side, srm_fast_ready, srm_large_fast_ready;
    bool srm_adaptive, srm_adaptive_has_last, srm_cq_dispatch, srm_cq_direct;
    uint32_t srm_adaptive_epoch, srm_adaptive_last_lane;
    uint64_t srm_adaptive_last;
    struct test_wq sq, srm_large_sq;
};
struct mlx5_wqe_ctrl_seg { uint8_t fm_ce_se, signature; };
/* Inject the CQ's error+cursor publication after the first no-error read,
 * exactly at the migration consumer acquire. Test the production helper. */
static uint64_t *inject_cons, *inject_error;
static uint64_t inject_cons_value, inject_error_value;
#define __atomic_load_n(pointer, order) ({ \
    __auto_type load_pointer = (pointer); \
    if ((void *)load_pointer == (void *)inject_cons) { \
        *inject_error = inject_error_value; \
        *inject_cons = inject_cons_value; \
        inject_cons = NULL; \
    } \
    __atomic_load_n(load_pointer, order); \
})
#include "helpers.inc"
#undef __atomic_load_n

static struct mlx5_srm_adaptive_directory directory;
static struct { void *ptr; size_t len; bool live; } maps[512];
static unsigned map_count, unmap_count, fail_mmap;
static void *fake_mmap(void *ptr, size_t len, int prot, int flags, int fd, off_t off)
{
    assert(!ptr && flags == MAP_SHARED && fd == 9);
    if (++map_count == fail_mmap) { errno = ENOMEM; --map_count; return MAP_FAILED; }
    assert(map_count < 512);
    void *p = calloc(1, len);
    assert(p);
    if (off == 9000) {
        assert(prot == PROT_READ);
        memcpy(p, &directory, sizeof(directory));
    } else {
        assert(prot == (PROT_READ|PROT_WRITE));
        if (off == 2000) {
            struct mlx5_sq_ctrl_page *c = p;
            c->adaptive_abi = MLX5_SRM_ADAPTIVE_ABI;
        }
    }
    maps[map_count] = (typeof(maps[0])){p, len, true};
    return p;
}
static int fake_munmap(void *p, size_t len)
{
    for (unsigned i = 1; i <= map_count; ++i)
        if (maps[i].ptr == p && maps[i].live) {
            assert(maps[i].len == len);
            maps[i].live = false;
            ++unmap_count;
            free(p);
            return 0;
        }
    assert(!"double unmap");
    return -1;
}
#define mmap fake_mmap
#define munmap fake_munmap
#include "mappers.inc"
#undef mmap
#undef munmap

static void test_hash(void)
{
    for (unsigned count = 1; count <= 64; ++count) {
        unsigned bins[64] = {0};
        for (unsigned id = 0; id < 32768; ++id) {
            unsigned b = mlx5_srm_adaptive_target(id, 0x12345678, count);
            assert(b < count);
            ++bins[b];
            if (count > 1) {
                unsigned old = mlx5_srm_adaptive_target(id, 0x12345678, count - 1);
                assert(b == old || b == count - 1);
            }
        }
        for (unsigned i = 0; i < count; ++i) {
            /* Even 64 lanes have ~512 samples: allow 20% statistical noise. */
            assert(bins[i] * count > 32768 * 80 / 100);
            assert(bins[i] * count < 32768 * 120 / 100);
        }
    }
}
static void test_route(void)
{
    struct mlx5_sq_ctrl_page c[4] = {0};
    struct mlx5_srm_mapping_bundle lane[4] = {0};
    struct mlx5_context ctx = {.srm_ctrl_map=c, .srm_adaptive_lane_count=4};
    struct test_ibv_qp ib = {&ctx};
    struct mlx5_qp qp = {.ibv_qp=&ib, .srm_adaptive=true, .srm_mapping=&lane[3],
        .sq_ctrl=&c[3], .sq_ctrl_slot_idx=3, .usr_rc_cnt=1,
        .srm_adaptive_has_last=true, .srm_adaptive_last_lane=3,
        .srm_adaptive_last=5, .sq={.wqe_cnt=8,.wqe_shift=6}};
    uint64_t ring[32]={0};
    for (unsigned i=0;i<4;++i) {
        ctx.srm_adaptive_lanes[i]=&lane[i]; lane[i].slot_idx=i;
        lane[i].kernel_qpn=100+i; lane[i].sq_map=(void *)(uintptr_t)(0x10000+i*4096);
        lane[i].adaptive_ctrl_base=c; lane[i].adaptive_lane_count=4;
        c[i].completion_error_idx=UINT64_MAX;
    }
    c[0].adaptive_count=1; c[0].adaptive_epoch=2;
    c[3].db_tail=5; c[3].cons_idx=4;
    /* Bind succeeds BEFORE completion and keeps the old accepted identity. */
    assert(!mlx5_srm_adaptive_route(&qp));
    assert(qp.srm_mapping==&lane[0] && qp.srm_adaptive_epoch==2);
    assert(qp.srm_adaptive_has_last && qp.srm_adaptive_last==5);
    assert(qp.srm_adaptive_last_lane==3);
    c[0].adaptive_epoch=4;
    assert(!mlx5_srm_adaptive_route(&qp));
    assert(qp.srm_adaptive_last_lane==3 && qp.srm_adaptive_last==5);
    c[0].adaptive_count=2; c[0].adaptive_epoch=6;
    while (mlx5_srm_adaptive_target(qp.usr_rc_cnt,c[0].adaptive_seed,2)!=1)
        c[0].adaptive_seed++;
    assert(!mlx5_srm_adaptive_route(&qp) && qp.sq_ctrl_slot_idx==1);
    assert(qp.srm_adaptive_last_lane==3 && qp.srm_adaptive_last==5);
    c[0].adaptive_count=1; c[0].adaptive_epoch=8;
    assert(!mlx5_srm_adaptive_route(&qp) && qp.sq_ctrl_slot_idx==0);
    /* Fill can complete while the old WQE is outstanding; only DB is gated. */
    mlx5_srm_adaptive_publish(&qp,ring,8,0,64);
    assert(ring[8]==64 && ring[16]==5 && ring[24]==4);
    assert(qp.srm_adaptive_last==1 && qp.srm_adaptive_last_lane==0);
    assert(mlx5_srm_adaptive_gate(&lane[0],&c[0],ring,8,0)==0);
    assert(c[0].adaptive_gate_wait_seq==1 && ring[8]==64);
    c[3].cons_idx=5;
    assert(mlx5_srm_adaptive_gate(&lane[0],&c[0],ring,8,0)==1);
    mlx5_srm_adaptive_publish(&qp,ring,8,1,128);
    assert(ring[25]==0 && qp.srm_adaptive_last==2);
    c[0].adaptive_epoch=9;
    assert(mlx5_srm_adaptive_route(&qp)==EAGAIN);
    c[0].adaptive_epoch=10; c[0].adaptive_count=0;
    assert(mlx5_srm_adaptive_route(&qp)==EPROTO);
    c[0].adaptive_count=1;
    c[0].adaptive_gate_error=1;
    assert(mlx5_srm_adaptive_route(&qp)==EIO);
}

static void test_dependency_errors_and_wrap(void)
{
    struct mlx5_sq_ctrl_page c[3]={0};
    struct mlx5_srm_mapping_bundle m={.adaptive_ctrl_base=c,.adaptive_lane_count=3};
    uint64_t ring[32]={0};
    for(unsigned i=0;i<3;++i) c[i].completion_error_idx=UINT64_MAX;
    ring[16]=5; ring[24]=2;
    c[1].cons_idx=3; c[1].completion_error_idx=3;
    /* An error before the predecessor has flushed cannot release its buffers. */
    assert(mlx5_srm_adaptive_gate(&m,&c[0],ring,8,0)==0);
    assert(!c[0].adaptive_gate_error);
    c[1].cons_idx=5;
    assert(mlx5_srm_adaptive_gate(&m,&c[0],ring,8,0)==-EIO);
    assert(c[0].adaptive_gate_error && c[0].adaptive_gate_error_idx==1);
    assert(c[0].cons_idx==0);

    c[0].adaptive_gate_error=0;
    c[1].completion_error_idx=UINT64_MAX; c[1].cons_idx=4;
    inject_cons=&c[1].cons_idx; inject_error=&c[1].completion_error_idx;
    inject_cons_value=5; inject_error_value=5;
    assert(mlx5_srm_adaptive_gate(&m,&c[0],ring,8,0)==-EIO && !inject_cons);
    c[0].adaptive_gate_error=0;
    c[1].adaptive_gate_error=1; c[1].adaptive_gate_error_idx=4;
    c[1].cons_idx=2;
    assert(mlx5_srm_adaptive_gate(&m,&c[0],ring,8,0)==0);
    c[1].cons_idx=3;
    assert(mlx5_srm_adaptive_gate(&m,&c[0],ring,8,0)==-EIO);
    /* A source failure beyond this dependency leaves the completed prefix valid. */
    c[0].adaptive_gate_error=0;
    ring[16]=2;
    assert(mlx5_srm_adaptive_gate(&m,&c[0],ring,8,0)==1);
    c[1].adaptive_gate_error=0; c[1].completion_error_idx=UINT64_MAX;
    c[1].cons_idx=UINT64_MAX; ring[16+7]=0; ring[24+7]=2;
    assert(mlx5_srm_adaptive_gate(&m,&c[0],ring,8,UINT64_MAX)==0);
    c[1].cons_idx=0;
    assert(mlx5_srm_adaptive_gate(&m,&c[0],ring,8,UINT64_MAX)==1);
    ring[24+1]=99;
    assert(mlx5_srm_adaptive_gate(&m,&c[0],ring,8,1)==-EIO);
    assert(c[0].adaptive_gate_error_idx==2);
    c[1].cons_idx=2;
    assert(mlx5_srm_adaptive_gate(&m,&c[0],ring,8,0)==1);
}

static void test_cross_swap(void)
{
    struct mlx5_sq_ctrl_page c[2]={0};
    struct mlx5_srm_mapping_bundle m={.adaptive_ctrl_base=c,.adaptive_lane_count=2};
    struct mlx5_qp a={.sq_ctrl_slot_idx=0}, b={.sq_ctrl_slot_idx=1};
    uint64_t x[32]={0},y[32]={0};
    c[0].completion_error_idx=c[1].completion_error_idx=UINT64_MAX;
    mlx5_srm_adaptive_publish(&a,x,8,0,64);
    mlx5_srm_adaptive_publish(&b,y,8,0,64);
    a.sq_ctrl_slot_idx=1; b.sq_ctrl_slot_idx=0;
    mlx5_srm_adaptive_publish(&a,y,8,1,64);
    mlx5_srm_adaptive_publish(&b,x,8,1,64);
    assert(mlx5_srm_adaptive_gate(&m,&c[0],x,8,0)==1);
    assert(mlx5_srm_adaptive_gate(&m,&c[1],y,8,0)==1);
    assert(mlx5_srm_adaptive_gate(&m,&c[0],x,8,1)==0);
    assert(mlx5_srm_adaptive_gate(&m,&c[1],y,8,1)==0);
    a.sq_ctrl_slot_idx=0; /* Another epoch before the first migration completes. */
    mlx5_srm_adaptive_publish(&a,x,8,2,64);
    assert(x[16+2]==2 && x[24+2]==2);
    c[0].cons_idx=c[1].cons_idx=1;
    assert(mlx5_srm_adaptive_gate(&m,&c[0],x,8,1)==1);
    assert(mlx5_srm_adaptive_gate(&m,&c[1],y,8,1)==1);
    assert(mlx5_srm_adaptive_gate(&m,&c[0],x,8,2)==0);
    c[1].cons_idx=2;
    assert(mlx5_srm_adaptive_gate(&m,&c[0],x,8,2)==1);
}
static void test_reserve_and_prefix(void)
{
    struct mlx5_sq_ctrl_page c={.completion_error_idx=UINT64_MAX};
    uint64_t slot=99,cons=99;
    for (unsigned i=0;i<5;++i) {
        assert(!srm_reserve_wqe_nonblocking(&c,8,&slot,&cons));
        assert(slot==i && cons==0);
    }
    assert(srm_reserve_wqe_nonblocking(&c,8,&slot,&cons)==EAGAIN);
    assert(c.resv_idx==5 && slot==4);
    c.cons_idx=1;
    assert(!srm_reserve_wqe_nonblocking(&c,8,&slot,&cons));
    assert(slot==5 && cons==1);
    c.completion_error_idx=2;
    assert(srm_reserve_wqe_nonblocking(&c,8,&slot,&cons)==EIO);
    c.completion_error_idx=UINT64_MAX; c.resv_idx=UINT64_MAX; c.cons_idx=UINT64_MAX;
    assert(!srm_reserve_wqe_nonblocking(&c,8,&slot,&cons));
    assert(slot==UINT64_MAX && c.resv_idx==0);
    uint64_t ring[16]={0};
    struct mlx5_wqe_ctrl_seg ctrl={.fm_ce_se=2,.signature=0x51};
    c.adaptive_posted_bytes=100;
    ring[8+7]=64; ring[8+0]=0; ring[8+1]=1024;
    mlx5_srm_adaptive_commit_db(&c,ring,8,7,3,&ctrl);
    assert(ring[15]==164 && ring[8]==164 && ring[9]==1188);
    assert(c.adaptive_posted_bytes==1188 && ctrl.fm_ce_se==10);
    assert((ctrl.signature ^ ctrl.fm_ce_se)==(0x51 ^ 2));
    /* No publication token, completion marker or zero-SGE ACK payload altered. */
    for (unsigned i=0;i<8;++i) assert(!ring[i]);
}
static struct mlx5_qp new_qp(void)
{
    struct mlx5_qp qp={.flags=MLX5_QP_FLAGS_HOLLOW_ORDERED,
        .hollow_rc=true,.sender_side=true,.sq_metadata_cnt=64,
        .sq={.wqe_cnt=64,.wqe_shift=6,.wrid=(void *)1}};
    return qp;
}
static void test_mapping(void)
{
    struct mlx5_context ctx={.ibv_ctx.context.cmd_fd=9};
    struct mlx5_qp qp=new_qp(), other=new_qp();
    pthread_mutex_init(&ctx.srm_mapping_mutex,NULL);
    directory=(struct mlx5_srm_adaptive_directory){.abi=MLX5_SRM_ADAPTIVE_ABI,
        .lane_count=4,.lane_stride=sizeof(directory.lane[0])};
    for (unsigned i=0;i<4;++i) directory.lane[i]=(struct mlx5_ib_modify_qp_resp){
        .kernel_qpn=100+i,.kernel_sq_wqe_cnt=64,.kernel_sq_wqe_shift=6,
        .kernel_sq_max_post=21,.kernel_sq_max_gs=2,.kernel_sq_qp_state_max_gs=2,
        .sq_mmap_offset=10000+i*10,.sq_mmap_len=4096,
        .sq_state_mmap_offset=2000,.sq_state_mmap_len=4096,.sq_state_slot_idx=i,
        .publish_mmap_offset=10001+i*10,.publish_mmap_len=4096,.publish_depth=64,
        .farm_uar_mmap_offset=10002+i*10,.farm_uar_mmap_len=4096,.farm_bf_buf_size=256,
        .farm_db_mmap_offset=10003+i*10,.farm_db_mmap_len=4096,.farm_direct_db_batch=32};
    struct mlx5_ib_modify_qp_resp resp=directory.lane[1];
    resp.adaptive_abi=MLX5_SRM_ADAPTIVE_ABI;
    resp.adaptive_mmap_offset=9000;resp.adaptive_mmap_len=sizeof(directory);
    /* Capability and geometry failures must be detected before activation. */
    qp.flags=0;
    assert(mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp)==EPROTO);
    assert(map_count==0 && !qp.srm_adaptive);
    qp.flags=MLX5_QP_FLAGS_HOLLOW_ORDERED;
    directory.lane_count=65;
    assert(mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp)==EPROTO);
    assert(!ctx.srm_adaptive_lane_count && map_count==unmap_count);
    directory.lane_count=4;
    fail_mmap=map_count+1;
    assert(mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp)==ENOMEM);
    assert(!qp.srm_adaptive);
    fail_mmap=0;
    unsigned earlier_maps=map_count, earlier_unmaps=unmap_count;
    assert(!mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp));
    assert(qp.srm_adaptive && ctx.srm_adaptive_lane_count==4 && map_count==earlier_maps+18);
    unsigned mapped=map_count;
    for (unsigned i=0;i<32768;++i) {
        other=new_qp();
        assert(!mlx5_srm_acquire_adaptive_mapping(&ctx,&other,&resp));
        mlx5_srm_release_mapping(&ctx,&other);
    }
    assert(map_count==mapped);
    struct mlx5_sq_ctrl_page *old=qp.sq_ctrl;
    mlx5_srm_release_mapping(&ctx,&qp);
    assert(unmap_count==earlier_unmaps+1); /* directory only; old completion refs stay valid */
    old->cons_idx=123;
    mlx5_srm_release_mappings(&ctx);
    assert(unmap_count==map_count);
    pthread_mutex_destroy(&ctx.srm_mapping_mutex);
}

static void test_mapping_retry(void)
{
    struct mlx5_context ctx={.ibv_ctx.context.cmd_fd=9};
    struct mlx5_qp qp=new_qp();
    struct mlx5_ib_modify_qp_resp resp=directory.lane[1];
    resp.adaptive_abi=MLX5_SRM_ADAPTIVE_ABI;
    resp.adaptive_mmap_offset=9000; resp.adaptive_mmap_len=sizeof(directory);
    pthread_mutex_init(&ctx.srm_mapping_mutex,NULL);
    fail_mmap=map_count+8; /* Fail after an earlier candidate was pinned. */
    assert(mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp)==ENOMEM);
    assert(!qp.srm_adaptive && !qp.srm_mapping && !ctx.srm_adaptive_lane_count);
    fail_mmap=0;
    assert(!mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp));
    assert(qp.srm_adaptive && ctx.srm_adaptive_lane_count==4);
    for(unsigned i=0;i<4;++i) {
        assert(ctx.srm_adaptive_lanes[i]->adaptive_ctrl_base==ctx.srm_ctrl_map);
        assert(ctx.srm_adaptive_lanes[i]->adaptive_lane_count==4);
    }
    mlx5_srm_release_mapping(&ctx,&qp);
    mlx5_srm_release_mappings(&ctx);
    assert(unmap_count==map_count);
    pthread_mutex_destroy(&ctx.srm_mapping_mutex);
}
int main(void)
{
    _Static_assert(sizeof(struct mlx5_sq_ctrl_page)==512,"shared ABI");
    _Static_assert(offsetof(struct mlx5_sq_ctrl_page,adaptive_abi)==320,"padding offset");
    test_hash(); test_route(); test_dependency_errors_and_wrap(); test_cross_swap();
    test_reserve_and_prefix(); test_mapping(); test_mapping_retry();
    puts("PASS: production adaptive helpers: stable random routes, two-phase DB gates, nonblocking reserve, byte prefix, signature, 32K mapping reuse/lifetime");
}
