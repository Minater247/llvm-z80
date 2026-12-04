# Z80 interrupt handoff

Tested two ways to share the XGM2 sample cursor between the mixer and the interrupt handler. Keeping the cursor in BC′ at interrupt entry saved 143 bytes and reached the first DAC write 217 T earlier than the tuned PC lookup. The lookup was faster with four retries per output. Kept the prototype for testing on more C programs before adding it to the compiler.

| XGM2 image | Code and data bytes | PCM total T | Worst PCM block T | Worst IRQ T | IRQ to first DAC write T |
|---|---:|---:|---:|---:|---:|
| Native SGDK | 6,426 | 431,093,710 | 24,106 | 493,380 | 115 |
| Committed compiler | 5,990 | 533,391,979 | 29,383 | 526,169 | 379 |
| Backed-up PC lookup | 6,119 | 484,828,357 | 26,704 | 526,302 | 540 |
| Tuned PC lookup | 6,118 | 454,513,160 | 24,831 | 526,319 | 557 |
| **Lookup-free handoff** | **5,975** | **454,370,659** | **24,829** | **526,092** | **340** |

The first run held the sample timer ready for all 32,768 PCM blocks. The second forced four failed reads before each paced foreground output.

| Four-retry workload | PCM total T | Worst PCM block T |
|---|---:|---:|
| Backed-up PC lookup | 503,928,421 | 27,648 |
| Tuned PC lookup | 473,613,224 | 25,867 |
| Lookup-free handoff | 477,449,903 | 26,083 |
