# Contributors

kepler-llm exists because people run it on old hardware and send back what
they find. Thank you to everyone who contributes fixes, tests, benchmarks,
hardware reports or documentation.

- NginxL — systemd user service example and installation docs (#3).
- flamesugar — lossless `GG_Q4_1` → `QF_Q4K` repack (#5), 8-byte SMEM
  bank-conflict-free GEMM tile with v4 loads/stores and 2-stage prefetch (#6),
  small-model GPU decode optimizations (+18–38% tg64, bit-exact) (#8),
  GPU-resident D2D prefix snapshot (#9), Q4_0 SoA-8 plus pure-LOP
  zero-I2F GEMV for Q8_0/Q6_K/Q5_K/Q4_K (+18–29% decode, lossless) (#10),
  and prefill GPU optimizations: split-SMEM GEMM tile with zero-I2F unpack
  and grid.y L2 reuse, batched norm/add/silu, gdn_r8/gdn_prep_b, hoisted
  conv/l2norm (+17–73% prefill, lossless; verified by the author on
  2× GeForce GTX 880M, sm_30) (#11).

Add yourself here in the same pull request as your first contribution.
