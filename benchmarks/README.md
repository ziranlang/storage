# Replacing a large document

From the Ziran checkout run `sh tools/native-env tools/private-app ./ziran run modules/storage/benchmarks/replace.ts`.
Each iteration writes a synthetic 12 MiB history plus one digit, reads it
back and conditionally replaces it with a small index. The benchmark checks
both values. Submission ends when the caller gets the handle. Durability
includes submission and ends when the handle reports success.

Linux medians in milliseconds over seven iterations on 24 December 2026

| Native storage | Read | Submit | Durable |
| --- | ---: | ---: | ---: |
| `5ea7684` | 16 | 14 | 21 |
| Direct comparison and UTF-8 validation | 12 | 8 | 10 |

This measures a warm filesystem without app rendering or history encoding.
