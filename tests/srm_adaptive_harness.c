#include <assert.h>
#include <errno.h>
#include <linux/types.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define MLX5_SRM_ADAPTIVE_MAX_LANES 32768U
#define MLX5_SRM_LANE_CHUNK_SHIFT 8U
#define MLX5_SRM_LANE_CHUNK_SIZE 256U
#define MLX5_SRM_LANE_CHUNKS 128U
#define MLX5_SRM_ADAPTIVE_ABI 0x41445105U
#define MLX5_QP_FLAGS_HOLLOW_ORDERED 1
#define MLX5_WQE_CTRL_CQ_UPDATE 8
#define SRM_RESERVE_MAX_WAIT_NS 5000000000ULL
#include "types.inc"

struct test_wq {
    int lock;
    void *qend, *wrid;
    uint32_t wqe_cnt, wqe_shift, max_post, max_gs, qp_state_max_gs;
};
struct mlx5_context {
    pthread_mutex_t srm_mapping_mutex;
    struct mlx5_srm_mapping_bundle *srm_mapping_bundles;
    struct mlx5_srm_peer_catalog **srm_adaptive_peers;
    struct mlx5_srm_mapping_bundle **srm_slot_maps;
    uint32_t srm_slot_capacity;
    void *srm_ctrl_map;
    size_t srm_ctrl_map_len;
    struct { struct { int cmd_fd; } context; } ibv_ctx;
};
struct test_ibv_qp { struct mlx5_context *context; };
#define to_mctx(x) (x)
struct mlx5_qp {
    struct test_ibv_qp *ibv_qp;
    struct mlx5_srm_peer_catalog *srm_peer;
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
    uint32_t srm_adaptive_epoch, srm_adaptive_last_lane, srm_adaptive_home;
    uint64_t srm_adaptive_last;
    struct test_wq sq, srm_large_sq;
};
struct mlx5_wqe_ctrl_seg { uint8_t fm_ce_se, signature; };
static unsigned fake_lock_calls, fake_backoffs;
static uint64_t fake_now, fake_time_step;
static struct mlx5_qp *wait_qp;
static struct mlx5_sq_ctrl_page *wait_old, *wait_target, *wait_master;
static uint64_t wait_target_resv, wait_target_db;
static unsigned wait_mode;
static void mlx5_spin_lock(int *lock)
{ assert(!*lock); *lock=1; ++fake_lock_calls; }
static void mlx5_spin_unlock(int *lock)
{ assert(*lock); *lock=0; }
static inline uint64_t srm_monotonic_ns(void)
{ uint64_t now=fake_now; fake_now+=fake_time_step; return now; }
static inline void srm_queue_backoff(unsigned attempt,uint64_t remaining)
{
    assert(wait_qp && !wait_qp->sq.lock);
    assert(attempt==fake_backoffs && remaining>0 && remaining<=SRM_RESERVE_MAX_WAIT_NS);
    assert(wait_target->resv_idx==wait_target_resv && wait_target->db_tail==wait_target_db);
    /* The old binding and last accepted ticket survive every blocked retry. */
    assert(wait_qp->sq_ctrl==wait_old && wait_qp->srm_adaptive_has_last);
    ++fake_backoffs;
    if (wait_mode==1) wait_old->cons_idx=wait_qp->srm_adaptive_last;
    else if (wait_mode==2) {
        wait_master->adaptive_count=4;wait_master->adaptive_epoch+=2;
    } else if (wait_mode==3) {
        wait_master->adaptive_count=2;wait_master->adaptive_epoch+=2;
        wait_old->cons_idx=wait_qp->srm_adaptive_last;
    } else if (wait_mode==5) {
        /* Simulate another data/ACK poster after lock release. The retry
         * must wait for its newly accepted ticket, not a stale snapshot. */
        wait_old->cons_idx=wait_qp->srm_adaptive_last;
        if(fake_backoffs==1) {
            ++wait_qp->srm_adaptive_last;
            ++wait_old->resv_idx;++wait_old->db_tail;
        }
    }
}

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

static struct mlx5_srm_adaptive_directory *directory;
static size_t directory_len;
static struct { void *ptr; size_t len; bool live; } maps[150000];
static unsigned map_count, unmap_count, fail_mmap;
static pthread_mutex_t map_mutex=PTHREAD_MUTEX_INITIALIZER;
static void *fake_mmap(void *ptr, size_t len, int prot, int flags, int fd, off_t off)
{
    pthread_mutex_lock(&map_mutex);
    assert(!ptr && flags == MAP_SHARED && fd == 9);
    if (++map_count == fail_mmap) { errno = ENOMEM; --map_count; pthread_mutex_unlock(&map_mutex); return MAP_FAILED; }
    assert(map_count < 150000);
    void *p = calloc(1, len);
    assert(p);
    if (off == 9000) {
        assert(prot == PROT_READ);
        memcpy(p, directory, directory_len);
    } else {
        assert(prot == (PROT_READ|PROT_WRITE));
        if (off == 2000) {
            struct mlx5_sq_ctrl_page *c = p;
            for (unsigned i=0;i<32768;++i) {
                c[i].adaptive_abi=MLX5_SRM_ADAPTIVE_ABI;
                c[i].adaptive_peer_id=i<10000?0:1;
            }
        }
    }
    maps[map_count] = (typeof(maps[0])){p, len, true};
    pthread_mutex_unlock(&map_mutex);
    return p;
}
static int fake_munmap(void *p, size_t len)
{
    pthread_mutex_lock(&map_mutex);
    for (unsigned i = 1; i <= map_count; ++i)
        if (maps[i].ptr == p && maps[i].live) {
            assert(maps[i].len == len);
            maps[i].live = false;
            ++unmap_count;
            free(p);
            pthread_mutex_unlock(&map_mutex);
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
    struct mlx5_context ctx = {.srm_ctrl_map=c};
    struct mlx5_srm_mapping_bundle *chunks[256]={0};
    struct mlx5_srm_peer_catalog peer={.mapped_count=4,.chunks={chunks}};
    struct test_ibv_qp ib = {&ctx};
    struct mlx5_qp qp = {.ibv_qp=&ib, .srm_peer=&peer, .srm_adaptive=true, .srm_mapping=&lane[3],
        .sq_ctrl=&c[3], .sq_ctrl_slot_idx=3, .usr_rc_cnt=1,
        .srm_adaptive_home=3, .srm_adaptive_has_last=true, .srm_adaptive_last_lane=3,
        .srm_adaptive_last=5, .sq={.wqe_cnt=8,.wqe_shift=6}};
    uint64_t ring[32]={0};
    for (unsigned i=0;i<4;++i) {
        chunks[i]=&lane[i]; lane[i].slot_idx=i;
        lane[i].kernel_qpn=100+i; lane[i].sq_map=(void *)(uintptr_t)(0x10000+i*4096);
        lane[i].adaptive_ctrl_base=c; lane[i].adaptive_lane_count=4;
        c[i].completion_error_idx=UINT64_MAX;
    }
    c[0].adaptive_count=1; c[0].adaptive_epoch=2;
    c[3].db_tail=5; c[3].cons_idx=4;
    /* Pending migration cannot change binding, reserve target space or DB. */
    assert(mlx5_srm_adaptive_route(&qp)==EINPROGRESS);
    assert(qp.srm_mapping==&lane[3] && qp.srm_adaptive_epoch==0);
    assert(c[0].resv_idx==0 && c[0].db_tail==0);
    for (unsigned i=0;i<32;i++) assert(!ring[i]);
    c[3].cons_idx=5;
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
    /* Admission drained the old ticket. The retained defensive DB gate
     * must already be open when the first new WQE is published. */
    mlx5_srm_adaptive_publish(&qp,ring,8,0,64);
    assert(ring[8]==64 && ring[16]==5 && ring[24]==4);
    assert(qp.srm_adaptive_last==1 && qp.srm_adaptive_last_lane==0);
    assert(mlx5_srm_adaptive_gate(&lane[0],&c[0],ring,8,0)==1);
    assert(c[0].adaptive_gate_wait_seq==0 && ring[8]==64);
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

/* Exercise real route helper: no first-send rehash; sparse users stay on
 * their homes; shrink only displaces retired lanes; expansion restores homes.
 * Slots are deliberately noncontiguous and belong to one simulated peer. */
static void test_sequential_home(void)
{
    struct mlx5_sq_ctrl_page c[16]={0};
    struct mlx5_srm_mapping_bundle lane[8]={0};
    struct mlx5_srm_mapping_bundle *chunks[256]={0};
    struct mlx5_context ctx={.srm_ctrl_map=c};
    struct mlx5_srm_peer_catalog peer={.mapped_count=8,.master_slot=1,.chunks={chunks}};
    struct test_ibv_qp ib={&ctx};
    for(unsigned i=0;i<8;i++) {
        chunks[i]=&lane[i];lane[i].slot_idx=2*i+1;
        lane[i].sq_map=(void *)(uintptr_t)(0x10000+i*4096);
        lane[i].adaptive_local_lane=i;
    }
    for(unsigned id=0;id<512;id++) {
        unsigned home=id%8, previous=home;
        struct mlx5_qp qp={.ibv_qp=&ib,.srm_peer=&peer,.srm_adaptive=true,
            .srm_mapping=&lane[home],.sq_ctrl=&c[2*home+1],
            .sq_ctrl_slot_idx=2*home+1,.srm_adaptive_home=home,
            .usr_rc_cnt=id,.sq={.wqe_cnt=8,.wqe_shift=6}};
        c[1].adaptive_seed=1234;c[1].adaptive_epoch=2;c[1].adaptive_count=8;
        assert(!mlx5_srm_adaptive_route(&qp));
        assert(qp.srm_mapping==&lane[home]&&!qp.srm_adaptive_has_last);
        for(unsigned count=7;count;--count) {
            c[1].adaptive_count=count;c[1].adaptive_epoch+=2;
            assert(!mlx5_srm_adaptive_route(&qp));
            unsigned now=qp.srm_mapping->adaptive_local_lane;
            assert(now<count&&qp.sq_ctrl_slot_idx==2*now+1);
            if(previous<count)assert(now==previous);
            previous=now;
        }
        for(unsigned count=2;count<=8;++count) {
            c[1].adaptive_count=count;c[1].adaptive_epoch+=2;
            assert(!mlx5_srm_adaptive_route(&qp));
            unsigned now=qp.srm_mapping->adaptive_local_lane;
            if(now!=previous)assert(now==count-1);
            if(home<count)assert(now==home);
            previous=now;
        }
        assert(qp.srm_mapping==&lane[home]);
    }
}

static void test_predecessor_errors_and_wrap(void)
{
    struct mlx5_sq_ctrl_page c[4]={0};
    struct mlx5_srm_mapping_bundle target={.slot_idx=0,.adaptive_ctrl_base=c,
        .adaptive_lane_count=4,.adaptive_peer_id=7};
    struct mlx5_qp qp={.srm_adaptive_has_last=true,.srm_adaptive_last_lane=3,
        .srm_adaptive_last=5};
    c[3].adaptive_peer_id=7;c[3].completion_error_idx=UINT64_MAX;
    c[3].cons_idx=4;
    assert(mlx5_srm_adaptive_predecessor_ready(&qp,&target)==EINPROGRESS);
    c[3].cons_idx=5;
    assert(!mlx5_srm_adaptive_predecessor_ready(&qp,&target));
    /* Published CQ error must be observed after consumer acquire. */
    c[3].cons_idx=4;
    inject_cons=&c[3].cons_idx;inject_error=&c[3].completion_error_idx;
    inject_cons_value=5;inject_error_value=5;
    assert(mlx5_srm_adaptive_predecessor_ready(&qp,&target)==EIO&&!inject_cons);
    c[3].completion_error_idx=3;c[3].cons_idx=4;
    assert(mlx5_srm_adaptive_predecessor_ready(&qp,&target)==EINPROGRESS);
    c[3].cons_idx=5;
    assert(mlx5_srm_adaptive_predecessor_ready(&qp,&target)==EIO);
    c[3].completion_error_idx=UINT64_MAX;
    c[3].adaptive_gate_error=1;c[3].adaptive_gate_error_idx=4;c[3].cons_idx=2;
    assert(mlx5_srm_adaptive_predecessor_ready(&qp,&target)==EINPROGRESS);
    c[3].cons_idx=3;
    assert(mlx5_srm_adaptive_predecessor_ready(&qp,&target)==EIO);
    qp.srm_adaptive_last=2;
    assert(!mlx5_srm_adaptive_predecessor_ready(&qp,&target));
    c[3].adaptive_gate_error=0;qp.srm_adaptive_last=0;c[3].cons_idx=UINT64_MAX;
    assert(mlx5_srm_adaptive_predecessor_ready(&qp,&target)==EINPROGRESS);
    c[3].cons_idx=0;
    assert(!mlx5_srm_adaptive_predecessor_ready(&qp,&target));
    c[3].adaptive_peer_id=8;
    assert(mlx5_srm_adaptive_predecessor_ready(&qp,&target)==EPROTO);
    c[3].adaptive_peer_id=7;qp.srm_adaptive_last_lane=4;
    assert(mlx5_srm_adaptive_predecessor_ready(&qp,&target)==EPROTO);
    qp.srm_adaptive_last_lane=3;target.adaptive_ctrl_base=NULL;
    assert(mlx5_srm_adaptive_predecessor_ready(&qp,&target)==EPROTO);
    qp.srm_adaptive_has_last=false;
    assert(!mlx5_srm_adaptive_predecessor_ready(&qp,&target));
}

static void test_blocking_route(void)
{
    struct mlx5_sq_ctrl_page c[4]={0};
    struct mlx5_srm_mapping_bundle lane[4]={0};
    struct mlx5_srm_mapping_bundle *chunks[256]={0};
    struct mlx5_context ctx={.srm_ctrl_map=c};
    struct mlx5_srm_peer_catalog peer={.mapped_count=4,.chunks={chunks}};
    struct test_ibv_qp ib={&ctx};
    for (unsigned i=0;i<4;i++) {
        chunks[i]=&lane[i];lane[i].slot_idx=i;lane[i].kernel_qpn=100+i;
        lane[i].sq_map=(void *)(uintptr_t)(0x10000+i*4096);
        lane[i].adaptive_ctrl_base=c;lane[i].adaptive_lane_count=4;
        c[i].completion_error_idx=UINT64_MAX;
    }
    for(unsigned scenario=0;scenario<6;scenario++) {
        struct mlx5_qp qp={.ibv_qp=&ib,.srm_peer=&peer,.srm_adaptive=true,
            .srm_mapping=&lane[3],.sq_ctrl=&c[3],.sq_ctrl_slot_idx=3,
            .srm_adaptive_home=3,.srm_adaptive_has_last=true,
            .srm_adaptive_last_lane=3,.srm_adaptive_last=5,
            .sq={.wqe_cnt=8,.wqe_shift=6},.usr_rc_cnt=1};
        c[0].adaptive_count=1;c[0].adaptive_epoch=2;
        c[0].adaptive_seed=0;c[3].cons_idx=4;c[3].resv_idx=5;c[3].db_tail=5;
        c[3].completion_error_idx=UINT64_MAX;
        c[0].resv_idx=7;c[0].db_tail=6;
        c[0].adaptive_gate_wait_seq=c[3].adaptive_gate_wait_seq=0;
        wait_qp=&qp;wait_old=&c[3];wait_target=wait_master=&c[0];
        wait_target_resv=7;wait_target_db=6;wait_mode=scenario;
        fake_lock_calls=fake_backoffs=0;fake_now=100;fake_time_step=1000000000ULL;
        if(scenario==3) {
            while(mlx5_srm_adaptive_target(qp.usr_rc_cnt,c[0].adaptive_seed,2)!=1)
                c[0].adaptive_seed++;
        }
        if(scenario==4)c[3].cons_idx=5;
        int ret=mlx5_srm_adaptive_lock_route(&qp);
        if(scenario==0) {
            assert(ret==EAGAIN&&!qp.sq.lock&&fake_backoffs>0);
            assert(qp.srm_mapping==&lane[3]&&qp.srm_adaptive_epoch==0);
            assert(qp.srm_adaptive_last==5&&qp.srm_adaptive_last_lane==3);
            /* Retry accepts no previous work twice and can now bind. */
            c[3].cons_idx=5;assert(!mlx5_srm_adaptive_lock_route(&qp));
            assert(qp.srm_mapping==&lane[0]&&qp.sq.lock);
            mlx5_spin_unlock(&qp.sq.lock);
        } else {
            assert(!ret&&qp.sq.lock);
            unsigned target=scenario==2?3:scenario==3?1:0;
            assert(qp.srm_mapping==&lane[target]);
            if(scenario==4)assert(!fake_backoffs&&fake_lock_calls==1);
            else if(scenario==5)assert(fake_backoffs==2&&fake_lock_calls==3);
            else assert(fake_backoffs==1&&fake_lock_calls==2);
            mlx5_spin_unlock(&qp.sq.lock);
        }
        assert(c[0].resv_idx==7&&c[0].db_tail==6);
        assert(c[0].adaptive_gate_wait_seq==0);
        assert(c[3].adaptive_gate_wait_seq==fake_backoffs+(scenario==0));
        assert(qp.srm_adaptive_last==(scenario==5?6:5)&&qp.srm_adaptive_last_lane==3);
    }
    wait_qp=NULL;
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
static void prepare_directory(unsigned peer_id, unsigned base, unsigned count)
{
    free(directory);
    directory_len=sizeof(*directory)+(size_t)count*sizeof(directory->lane[0]);
    directory=calloc(1,directory_len);
    assert(directory);
    *directory=(struct mlx5_srm_adaptive_directory){.abi=MLX5_SRM_ADAPTIVE_ABI,
        .lane_count=count,.lane_stride=sizeof(directory->lane[0]),.peer_id=peer_id,
        .master_slot=base,.global_slot_capacity=32768,.generation=count};
    for(unsigned i=0;i<count;++i) directory->lane[i]=(struct mlx5_ib_modify_qp_resp){
        .kernel_qpn=100+base+i,.kernel_sq_wqe_cnt=64,.kernel_sq_wqe_shift=6,
        .kernel_sq_max_post=21,.kernel_sq_max_gs=2,.kernel_sq_qp_state_max_gs=2,
        .sq_mmap_offset=100000+(base+i)*10,.sq_mmap_len=4096,
        .sq_state_mmap_offset=2000,.sq_state_mmap_len=32768*512,.sq_state_slot_idx=base+i,
        .publish_mmap_offset=100001+(base+i)*10,.publish_mmap_len=4096,.publish_depth=64,
        .farm_uar_mmap_offset=100002+(base+i)*10,.farm_uar_mmap_len=4096,.farm_bf_buf_size=256,
        .farm_db_mmap_offset=100003+(base+i)*10,.farm_db_mmap_len=4096,.farm_direct_db_batch=32};
}
static struct mlx5_ib_modify_qp_resp mapping_response(void)
{
    struct mlx5_ib_modify_qp_resp resp=directory->lane[0];
    resp.adaptive_abi=MLX5_SRM_ADAPTIVE_ABI;
    resp.adaptive_mmap_offset=9000;resp.adaptive_mmap_len=directory_len;
    return resp;
}
struct concurrent_mapping_args { struct mlx5_context *ctx; struct mlx5_ib_modify_qp_resp resp; };
static void *map_same_peer(void *ptr)
{
    struct concurrent_mapping_args *a=ptr;
    for(unsigned i=0;i<32;++i) {
        struct mlx5_qp q=new_qp();
        assert(!mlx5_srm_acquire_adaptive_mapping(a->ctx,&q,&a->resp));
        assert(q.srm_peer->mapped_count==4);
        mlx5_srm_release_mapping(a->ctx,&q);
    }
    return NULL;
}
static void test_mapping(void)
{
    struct mlx5_context ctx={.ibv_ctx.context.cmd_fd=9};
    struct mlx5_qp qp=new_qp(), other=new_qp();
    pthread_mutex_init(&ctx.srm_mapping_mutex,NULL);
    prepare_directory(0,0,4);
    struct mlx5_ib_modify_qp_resp resp=mapping_response();
    qp.flags=0;
    /* Ordinary READ/WRITE applications do not set the bRPC ordered opt-in.
     * Protocol/layout rejection must still work without mutating their QP. */
    resp.adaptive_abi--;
    assert(mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp)==EPROTO);
    assert(map_count==0 && !qp.srm_adaptive && !qp.flags);
    resp.adaptive_abi=MLX5_SRM_ADAPTIVE_ABI;
    directory->lane_count=32769;
    assert(mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp)==EPROTO);
    assert(!ctx.srm_adaptive_peers && map_count==unmap_count);
    directory->lane_count=4;
    /* The kernel-assigned home is a separate field from the currently
     * selected descriptor. Reject an invalid home before publishing maps. */
    resp.adaptive_home_lane=4;
    assert(mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp)==EPROTO);
    assert(!ctx.srm_adaptive_peers && map_count==unmap_count);
    resp.adaptive_home_lane=0;
    fail_mmap=map_count+1;
    assert(mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp)==ENOMEM);
    assert(!qp.srm_adaptive && !qp.flags);
    fail_mmap=0;
    assert(!mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp));
    assert(qp.srm_adaptive && qp.srm_peer->mapped_count==4);
    assert(qp.flags & MLX5_QP_FLAGS_HOLLOW_ORDERED);
    struct mlx5_srm_mapping_bundle *old=qp.srm_mapping;
    struct mlx5_sq_ctrl_page *oldctrl=qp.sq_ctrl;
    unsigned mapped=map_count, unmapped=unmap_count;
    for(unsigned i=0;i<32768;++i) {
        other=new_qp();
        assert(!mlx5_srm_acquire_adaptive_mapping(&ctx,&other,&resp));
        assert(other.srm_peer==qp.srm_peer);
        mlx5_srm_release_mapping(&ctx,&other);
    }
    /* Per-attach immutable directory is unmapped; data mapping count fixed. */
    assert(map_count-mapped==32768 && unmap_count-unmapped==32768);
    pthread_t workers[4];
    struct concurrent_mapping_args args={&ctx,resp};
    for(unsigned i=0;i<4;++i) assert(!pthread_create(&workers[i],NULL,map_same_peer,&args));
    for(unsigned i=0;i<4;++i) assert(!pthread_join(workers[i],NULL));
    assert(qp.srm_mapping==old);
    /* An incomplete expansion must not publish a partially prepared count. */
    prepare_directory(0,0,6);resp=mapping_response();
    fail_mmap=map_count+7;
    pthread_mutex_lock(&qp.srm_peer->refresh_mutex);
    assert(mlx5_srm_map_adaptive_directory(&ctx,&qp,&resp,qp.srm_peer)==ENOMEM);
    pthread_mutex_unlock(&qp.srm_peer->refresh_mutex);
    assert(qp.srm_peer->mapped_count==4 && qp.srm_mapping==old);
    assert(!mlx5_srm_catalog_lane(qp.srm_peer,4));
    fail_mmap=0;
    pthread_mutex_lock(&qp.srm_peer->refresh_mutex);
    assert(!mlx5_srm_map_adaptive_directory(&ctx,&qp,&resp,qp.srm_peer));
    pthread_mutex_unlock(&qp.srm_peer->refresh_mutex);
    assert(qp.srm_peer->mapped_count==6);
    prepare_directory(0,0,9000);
    resp=mapping_response();
    pthread_mutex_lock(&qp.srm_peer->refresh_mutex);
    assert(!mlx5_srm_map_adaptive_directory(&ctx,&qp,&resp,qp.srm_peer));
    pthread_mutex_unlock(&qp.srm_peer->refresh_mutex);
    assert(qp.srm_mapping==old && qp.sq_ctrl==oldctrl);
    assert(qp.srm_peer->mapped_count==9000);
    assert(mlx5_srm_catalog_lane(qp.srm_peer,8192)->slot_idx==8192);
    assert(!mlx5_srm_catalog_lane(qp.srm_peer,9000));
    prepare_directory(1,10000,4);
    resp=mapping_response();
    assert(!mlx5_srm_acquire_adaptive_mapping(&ctx,&other,&resp));
    assert(other.srm_peer!=qp.srm_peer && other.srm_peer->peer_id==1);
    assert(mlx5_srm_catalog_lane(other.srm_peer,2)->slot_idx==10002);
    assert(mlx5_srm_catalog_lane(qp.srm_peer,2)->slot_idx==2);
    /* The kernel-selected local home must survive mapping even when the
     * group's global control slots start far above zero. */
    struct mlx5_qp selected=new_qp();
    struct mlx5_ib_modify_qp_resp selected_resp=directory->lane[3];
    selected_resp.adaptive_abi=resp.adaptive_abi;
    selected_resp.adaptive_mmap_offset=resp.adaptive_mmap_offset;
    selected_resp.adaptive_mmap_len=resp.adaptive_mmap_len;
    selected_resp.adaptive_home_lane=3;
    assert(!mlx5_srm_acquire_adaptive_mapping(&ctx,&selected,&selected_resp));
    assert(selected.srm_adaptive_home==3&&selected.sq_ctrl_slot_idx==10003);
    assert(selected.srm_mapping==mlx5_srm_catalog_lane(other.srm_peer,3));
    mlx5_srm_release_mapping(&ctx,&selected);
    uint64_t dep[32]={0};dep[16]=1;dep[24]=2;
    assert(mlx5_srm_adaptive_gate(other.srm_mapping,other.sq_ctrl,dep,8,0)==-EIO);
    assert(other.sq_ctrl->adaptive_gate_error && other.sq_ctrl->cons_idx==0);
    mlx5_srm_release_mapping(&ctx,&other);
    mlx5_srm_release_mapping(&ctx,&qp);
    oldctrl->cons_idx=123;
    mlx5_srm_release_mappings(&ctx);
    assert(unmap_count==map_count);
    pthread_mutex_destroy(&ctx.srm_mapping_mutex);
}

static void test_mapping_retry(void)
{
    struct mlx5_context ctx={.ibv_ctx.context.cmd_fd=9};
    struct mlx5_qp qp=new_qp();
    prepare_directory(0,0,4);
    struct mlx5_ib_modify_qp_resp resp=mapping_response();
    pthread_mutex_init(&ctx.srm_mapping_mutex,NULL);
    fail_mmap=map_count+8;
    assert(mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp)==ENOMEM);
    assert(!qp.srm_adaptive && !qp.srm_mapping);
    assert(ctx.srm_adaptive_peers && ctx.srm_adaptive_peers[0]->mapped_count==0);
    fail_mmap=0;
    assert(!mlx5_srm_acquire_adaptive_mapping(&ctx,&qp,&resp));
    assert(qp.srm_adaptive && qp.srm_peer->mapped_count==4);
    for(unsigned i=0;i<4;++i) {
        struct mlx5_srm_mapping_bundle *m=mlx5_srm_catalog_lane(qp.srm_peer,i);
        assert(m->adaptive_ctrl_base==ctx.srm_ctrl_map && m->adaptive_lane_count==32768);
    }
    mlx5_srm_release_mapping(&ctx,&qp);
    mlx5_srm_release_mappings(&ctx);
    assert(unmap_count==map_count);
    pthread_mutex_destroy(&ctx.srm_mapping_mutex);
    free(directory);directory=NULL;
}
int main(void)
{
    _Static_assert(sizeof(struct mlx5_sq_ctrl_page)==512,"shared ABI");
    _Static_assert(offsetof(struct mlx5_sq_ctrl_page,adaptive_abi)==320,"padding offset");
    test_hash(); test_route(); test_sequential_home();
    test_predecessor_errors_and_wrap(); test_blocking_route(); test_dependency_errors_and_wrap(); test_cross_swap();
    test_reserve_and_prefix(); test_mapping(); test_mapping_retry();
    puts("PASS: production adaptive helpers: sequential homes, pre-reservation blocking migration, safe timeout retry, DB gates, nonblocking reserve, 9K candidate growth, peer isolation, concurrent refresh, failed expansion retry, 32K mapping reuse/lifetime");
}
