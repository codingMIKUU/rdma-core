# Ordered Hollow RC streams

`MLX5_HOLLOW_RC_ORDERED=1` is an opt-in provider policy captured at logical QP
creation. It does not change the public verbs/kernel ABI or existing MPI defaults.

1. All sends on that logical QP use its small physical KQP, including messages
   above the large-message threshold. Independent small/large physical QPs do
   not preserve the byte order required by stream-oriented RPC transports.
2. The existing logical-QP SQ lock remains held during posting. A stream's data
   writer and receive-side ACK producer may post concurrently; `cur_post`, WQE
   construction and completion-marker publication must not race. Other logical
   QPs still use the shared physical SQ's atomic reservation mechanism.

Without the variable, the prior size-aware, lock-free Hollow posting policy is
unchanged. Normal RC QPs retain their existing locking regardless of the variable.

The brpc `rdma_hollow_rc` backend sets the variable before QP creation. Validate
with independent connections, concurrent request/response traffic, payloads
spanning multiple receive blocks, and echoed payload verification. A single
connection with small requests is not sufficient to exercise concurrent ACK/data
posting. Already-corrupted kernel SQs require module reload before retesting a
corrected provider.
