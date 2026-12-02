# 诊断批次 formal23

- C1 (#423) Mac, Apple clang 21 C++23 Release, report only; bench/formal identical in both trees
- base = aab21a50, Apple clang C++23 `954521a373a7a49f…`；head = f5e12da2, Apple clang C++23 `ef0ef9bfa82a8b26…`
- A/A：hdaa 是 head 的另一份；每个二进制 3 份文件轮换
- 只报，不判定。区间：逐周期 log 比值，双侧 95%，Bonferroni k=3；"轮中位数"是逐轮比值的中位数（不受离群轮影响）
- FREEZE.json sha256 `1a025dd870a5cf17ca920c5ce7a66db178d41d071fc62b88af5e8caad2bed38e`；mac_gate.py `fad50bd8854112ed351b2d21816d18e5e8553d1eca353afeb9dcc4481da212d5`

## 合并 2 批

| 比值 | read_sum | mutate | emit_after | load | reload | total |
| --- | --- | --- | --- | --- | --- | --- |
| head/base | 1.0035 [0.9960, 1.0110] 轮中位数 1.0053 | 1.0074 [1.0010, 1.0139] 轮中位数 1.0051 | 0.9909 [0.9834, 0.9985] 轮中位数 0.9881 | 1.0016 [0.9960, 1.0072] 轮中位数 0.9979 | 1.0000 [0.9943, 1.0057] 轮中位数 1.0016 | 1.0026 [0.9969, 1.0084] 轮中位数 1.0027 |
| hdaa/head（A/A） | 0.9992 [0.9930, 1.0055] 轮中位数 1.0014 | 0.9963 [0.9905, 1.0021] 轮中位数 0.9993 | 0.9979 [0.9899, 1.0060] 轮中位数 0.9964 | 0.9981 [0.9910, 1.0052] 轮中位数 0.9957 | 1.0029 [0.9977, 1.0081] 轮中位数 1.0019 | 0.9989 [0.9939, 1.0039] 轮中位数 1.0003 |

## formal-1

| 比值 | read_sum | mutate | emit_after | load | reload | total |
| --- | --- | --- | --- | --- | --- | --- |
| head/base | 1.0040 [0.9921, 1.0159] 轮中位数 1.0043 | 1.0087 [0.9994, 1.0181] 轮中位数 1.0056 | 0.9913 [0.9816, 1.0011] 轮中位数 0.9892 | 1.0016 [0.9939, 1.0095] 轮中位数 1.0016 | 0.9996 [0.9912, 1.0080] 轮中位数 0.9992 | 1.0032 [0.9941, 1.0124] 轮中位数 1.0028 |
| hdaa/head（A/A） | 0.9994 [0.9899, 1.0090] 轮中位数 1.0022 | 0.9985 [0.9900, 1.0070] 轮中位数 1.0031 | 0.9976 [0.9869, 1.0084] 轮中位数 0.9960 | 0.9993 [0.9889, 1.0098] 轮中位数 0.9992 | 1.0055 [0.9980, 1.0130] 轮中位数 1.0046 | 1.0000 [0.9925, 1.0075] 轮中位数 1.0004 |

## formal-2

| 比值 | read_sum | mutate | emit_after | load | reload | total |
| --- | --- | --- | --- | --- | --- | --- |
| head/base | 1.0030 [0.9935, 1.0125] 轮中位数 1.0061 | 1.0062 [0.9971, 1.0153] 轮中位数 1.0037 | 0.9905 [0.9787, 1.0024] 轮中位数 0.9868 | 1.0015 [0.9932, 1.0099] 轮中位数 0.9947 | 1.0004 [0.9925, 1.0084] 轮中位数 1.0027 | 1.0021 [0.9948, 1.0094] 轮中位数 1.0027 |
| hdaa/head（A/A） | 0.9991 [0.9907, 1.0075] 轮中位数 0.9996 | 0.9942 [0.9860, 1.0024] 轮中位数 0.9967 | 0.9983 [0.9860, 1.0107] 轮中位数 0.9979 | 0.9968 [0.9869, 1.0068] 轮中位数 0.9946 | 1.0003 [0.9930, 1.0077] 轮中位数 0.9997 | 0.9978 [0.9911, 1.0046] 轮中位数 0.9996 |

## 环境

- 开跑条件 formal-1：utc=2026-12-02T11:11:20+00:00, ok=True, quiet_s_required=180.0, waited_s=240.9, load1=1.2, quiet_s=240.9, screen={'WindowServer': 1.3, 'UURemoteServer': 0.2, 'parsecd': 0.0}, remote_active=[], screen_over=[], screen_gated=True
- 开跑条件 formal-2：utc=2026-12-02T11:17:35+00:00, ok=True, quiet_s_required=180.0, waited_s=240.9, load1=1.25, quiet_s=240.9, screen={'WindowServer': 1.3, 'UURemoteServer': 0.0, 'parsecd': 0.0}, remote_active=[], screen_over=[], screen_gated=True
- formal-1：2026-12-02T11:15:20+00:00 → 2026-12-02T11:17:35+00:00，CPU 采样 {'samples': 66, 'other_busy_samples': 1, 'compile_samples': 0, 'other_busy_top': {'Codex (Aperitif Renderer)': 1}, 'chrome_busy_mean': 0, 'chrome_busy_max': 0, 'load1_max': 1.84}
- formal-2：2026-12-02T11:21:36+00:00 → 2026-12-02T11:23:43+00:00，CPU 采样 {'samples': 63, 'other_busy_samples': 1, 'compile_samples': 0, 'other_busy_top': {'launchd': 1}, 'chrome_busy_mean': 0, 'chrome_busy_max': 0, 'load1_max': 2.2}
