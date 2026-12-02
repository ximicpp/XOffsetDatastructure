# 诊断批次 formal20

- C1 (#423) Mac, Apple clang 21 C++20 Release, report only; bench/formal identical in both trees
- base = aab21a50, Apple clang C++20 `b1d76f358ffe244a…`；head = f5e12da2, Apple clang C++20 `00b0db80dac84e3d…`
- A/A：hdaa 是 head 的另一份；每个二进制 3 份文件轮换
- 只报，不判定。区间：逐周期 log 比值，双侧 95%，Bonferroni k=3；"轮中位数"是逐轮比值的中位数（不受离群轮影响）
- FREEZE.json sha256 `794fc2ae0f5915579425c5c2797490df4ca62f06e0e501c88c0a8aebb6499677`；mac_gate.py `fad50bd8854112ed351b2d21816d18e5e8553d1eca353afeb9dcc4481da212d5`

## 合并 2 批

| 比值 | read_sum | mutate | emit_after | load | reload | total |
| --- | --- | --- | --- | --- | --- | --- |
| head/base | 0.9985 [0.9915, 1.0055] 轮中位数 0.9988 | 1.0004 [0.9950, 1.0058] 轮中位数 1.0007 | 0.9687 [0.9621, 0.9754] 轮中位数 0.9690 | 0.9923 [0.9860, 0.9986] 轮中位数 0.9955 | 0.9821 [0.9760, 0.9883] 轮中位数 0.9848 | 0.9941 [0.9891, 0.9992] 轮中位数 0.9953 |
| hdaa/head（A/A） | 0.9983 [0.9918, 1.0048] 轮中位数 1.0005 | 0.9996 [0.9935, 1.0056] 轮中位数 1.0002 | 0.9958 [0.9888, 1.0029] 轮中位数 0.9985 | 1.0012 [0.9950, 1.0075] 轮中位数 1.0013 | 0.9980 [0.9923, 1.0038] 轮中位数 0.9971 | 0.9986 [0.9935, 1.0037] 轮中位数 1.0002 |

## formal-1

| 比值 | read_sum | mutate | emit_after | load | reload | total |
| --- | --- | --- | --- | --- | --- | --- |
| head/base | 1.0011 [0.9908, 1.0114] 轮中位数 0.9992 | 1.0012 [0.9937, 1.0087] 轮中位数 0.9999 | 0.9723 [0.9635, 0.9811] 轮中位数 0.9716 | 0.9909 [0.9828, 0.9990] 轮中位数 0.9920 | 0.9853 [0.9775, 0.9932] 轮中位数 0.9879 | 0.9962 [0.9888, 1.0036] 轮中位数 0.9944 |
| hdaa/head（A/A） | 1.0000 [0.9907, 1.0094] 轮中位数 1.0012 | 1.0005 [0.9921, 1.0090] 轮中位数 1.0009 | 0.9951 [0.9860, 1.0043] 轮中位数 0.9973 | 1.0022 [0.9925, 1.0121] 轮中位数 1.0009 | 0.9959 [0.9892, 1.0026] 轮中位数 0.9979 | 0.9994 [0.9924, 1.0065] 轮中位数 1.0005 |

## formal-2

| 比值 | read_sum | mutate | emit_after | load | reload | total |
| --- | --- | --- | --- | --- | --- | --- |
| head/base | 0.9959 [0.9862, 1.0057] 轮中位数 0.9975 | 0.9996 [0.9917, 1.0076] 轮中位数 1.0016 | 0.9652 [0.9551, 0.9755] 轮中位数 0.9672 | 0.9937 [0.9837, 1.0038] 轮中位数 0.9976 | 0.9789 [0.9693, 0.9887] 轮中位数 0.9830 | 0.9920 [0.9850, 0.9991] 轮中位数 0.9954 |
| hdaa/head（A/A） | 0.9966 [0.9874, 1.0059] 轮中位数 0.9990 | 0.9986 [0.9896, 1.0076] 轮中位数 0.9984 | 0.9965 [0.9855, 1.0077] 轮中位数 0.9990 | 1.0002 [0.9922, 1.0082] 轮中位数 1.0015 | 1.0001 [0.9906, 1.0097] 轮中位数 0.9969 | 0.9978 [0.9903, 1.0055] 轮中位数 0.9987 |

## 环境

- 开跑条件 formal-1：utc=2026-12-02T10:10:41+00:00, ok=True, quiet_s_required=180.0, waited_s=1056.1, load1=1.47, quiet_s=756.0, screen={'WindowServer': 1.1, 'UURemoteServer': 0.0, 'parsecd': 0.0}, remote_active=[], screen_over=[], screen_gated=True
- 开跑条件 formal-2：utc=2026-12-02T10:30:32+00:00, ok=True, quiet_s_required=180.0, waited_s=240.9, load1=1.42, quiet_s=240.9, screen={'WindowServer': 1.2, 'UURemoteServer': 0.0, 'parsecd': 0.0}, remote_active=[], screen_over=[], screen_gated=True
- formal-1：2026-12-02T10:28:17+00:00 → 2026-12-02T10:30:32+00:00，CPU 采样 {'samples': 66, 'other_busy_samples': 2, 'compile_samples': 0, 'other_busy_top': {'Codex (Aperitif Renderer)': 1, 'UURemote': 1}, 'chrome_busy_mean': 0, 'chrome_busy_max': 0, 'load1_max': 2.58}
- formal-2：2026-12-02T10:34:33+00:00 → 2026-12-02T10:36:40+00:00，CPU 采样 {'samples': 63, 'other_busy_samples': 1, 'compile_samples': 0, 'other_busy_top': {'Claude Helper (Renderer)': 1}, 'chrome_busy_mean': 0, 'chrome_busy_max': 0, 'load1_max': 1.95}
