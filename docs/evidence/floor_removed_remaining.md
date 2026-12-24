# 剔除不可达格后的分数与剩余表
## 1. 不可达清单（56格，当前及上限均为地板1.0，增量0）
| 测试集 | 测试 | 不可达组 | 格数 |
|---|---|---|---:|
| libcbench | libc-bench b_malloc_thread_local (0) (seconds) | rv-musl, la-musl | 2 |
| libcbench | libc-bench b_malloc_thread_stress (0) (seconds) | rv-musl, la-musl | 2 |
| libcbench | libc-bench b_pthread_uselesslock (0) (seconds) | rv-glibc, la-glibc, rv-musl, la-musl | 4 |
| libcbench | libc-bench b_regex_compile ("(a|b|c)*d*b") (seconds) | rv-musl, la-musl | 2 |
| libcbench | libc-bench b_regex_search ("(a|b|c)*d*b") (seconds) | rv-musl, la-musl | 2 |
| libcbench | libc-bench b_regex_search ("a{25}b") (seconds) | rv-glibc, la-glibc, rv-musl, la-musl | 4 |
| libcbench | libc-bench b_string_strchr (0) (seconds) | rv-glibc, la-glibc, rv-musl, la-musl | 4 |
| libcbench | libc-bench b_string_strlen (0) (seconds) | rv-glibc, la-glibc, rv-musl, la-musl | 4 |
| libcbench | libc-bench b_string_strstr ("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaac") (seconds) | rv-glibc, la-glibc, rv-musl, la-musl | 4 |
| libcbench | libc-bench b_string_strstr ("aaaaaaaaaaaaaaaaaaaaaaaaac") (seconds) | rv-glibc, la-glibc, rv-musl, la-musl | 4 |
| libcbench | libc-bench b_string_strstr ("aaaaaaaaaaaaaacccccccccccc") (seconds) | rv-glibc, la-glibc, rv-musl, la-musl | 4 |
| libcbench | libc-bench b_string_strstr ("abcdefghijklmnopqrstuvwxyz") (seconds) | rv-glibc, la-glibc, rv-musl, la-musl | 4 |
| libcbench | libc-bench b_string_strstr ("azbycxdwevfugthsirjqkplomn") (seconds) | rv-glibc, la-glibc, rv-musl, la-musl | 4 |
| libcbench | libc-bench b_utf8_bigbuf (0) (seconds) | rv-musl, la-musl | 2 |
| libcbench | libc-bench b_utf8_onebyone (0) (seconds) | rv-musl, la-musl | 2 |
| lmbench | lmbench bw_file_rd io_only | rv-glibc, la-glibc, rv-musl, la-musl | 4 |
| lmbench | lmbench bw_file_rd open2close | rv-glibc, la-glibc, rv-musl, la-musl | 4 |

不可达格合计：**56 格**，当前得分 **56.00**，满分 **112.00**，不可增长缺口 **56.00**。

## 2. 总分剔除
| 项目 | 数值 |
|---|---:|
| 全部性能格 | 392 格 |
| 全部性能格当前得分 | 700.13 |
| 全部性能格满分 | 784.00 |
| 全部性能格总缺口 | 83.87 |
| 不可达格数 | 56 |
| 不可达格当前得分 | 56.00 |
| 不可达格满分 | 112.00 |
| 不可达格不可增长缺口 | 56.00 |
| 剔除后剩余格数 | 336 |
| 剔除后剩余格当前得分 | 644.13 |
| 剔除后剩余格满分 | 672.00 |
| 剔除后剩余缺口 | 27.87 |
| 含固定项2094时当前总分 | 2794.13 |
| 含固定项且剔除不可达格后当前分 | 2738.13 |
| 含固定项且剔除不可达格后上限 | 2766.00 |

## 3. 剩余336格按测试集汇总
| 测试集 | 剩余格数 | 当前得分 | 剩余满分 | 剩余缺口 | 其中score<1.9格数 |
|---|---:|---:|---:|---:|---:|
| lmbench | 136 | 264.66 | 272.00 | 7.34 | 16 |
| libcbench | 60 | 101.89 | 120.00 | 18.11 | 30 |
| iozone | 80 | 158.88 | 160.00 | 1.12 | 0 |
| iperf | 24 | 47.44 | 48.00 | 0.56 | 0 |
| netperf | 20 | 39.56 | 40.00 | 0.44 | 0 |
| cyclictest | 16 | 31.70 | 32.00 | 0.30 | 0 |
| 合计 | 336 | 644.13 | 672.00 | 27.87 | 46 |

## 4. 剩余336格明细（用户态指令数、基线总计指令数/阈值、目前得分）
> 说明：libcbench 为时间格，用户态主循环占绝大多数，表中“≈”为实测总guest指令（用户态近似/上限；strlen/memset/strchr 已反汇编验证残差<0.6%）；lmbench `bw_mmap_rd` 为二进制 `bread` 固定 132,096 指令/512KB；其余 lmbench 为 syscall/fs/fork/pipe 等内核主导，用户态指令不是约束；吞吐/速率类格给基线阈值。
| 测试集 | 组 | 测试 | 用户态指令数 | 基线总计指令数/阈值 | 目前得分 |
|---|---|---|---|---:|---:|
| lmbench | la-glibc | lmbench Pagefaults on /var/tmp/XXX:(microseconds) | —（内核主导） | 489,119 | 2.000 |
| lmbench | la-glibc | lmbench Pipe bandwidth:(MB/sec) | —（内核主导） | 127.244 MB/s 阈值 | 1.957 |
| lmbench | la-glibc | lmbench Pipe latency:(microseconds) | —（内核主导） | 70,955 | 1.969 |
| lmbench | la-glibc | lmbench Process fork+/bin/sh -c:(microseconds) | —（内核主导） | 460,005,100 | 1.999 |
| lmbench | la-glibc | lmbench Process fork+execve:(microseconds) | —（内核主导） | 1,002,167 | 1.636 |
| lmbench | la-glibc | lmbench Process fork+exit:(microseconds) | —（内核主导） | 2,204,594 | 1.837 |
| lmbench | la-glibc | lmbench Select on 100 fd's:(microseconds) | —（内核主导） | 28,028 | 1.958 |
| lmbench | la-glibc | lmbench Signal handler installation:(microseconds) | —（内核主导） | 9,425 | 1.895 |
| lmbench | la-glibc | lmbench Signal handler overhead:(microseconds) | —（内核主导） | 12,945 | 1.963 |
| lmbench | la-glibc | lmbench Simple fstat:(microseconds) | —（内核主导） | 14,773 | 1.963 |
| lmbench | la-glibc | lmbench Simple open/close:(microseconds) | —（内核主导） | 250,618 | 1.997 |
| lmbench | la-glibc | lmbench Simple read:(microseconds) | —（内核主导） | 8,410 | 1.972 |
| lmbench | la-glibc | lmbench Simple stat:(microseconds) | —（内核主导） | 212,628 | 1.996 |
| lmbench | la-glibc | lmbench Simple syscall:(microseconds) | —（内核主导） | 4,625 | 1.972 |
| lmbench | la-glibc | lmbench Simple write:(microseconds) | —（内核主导） | 8,438 | 1.979 |
| lmbench | la-glibc | lmbench bw_mmap_rd mmap_only | 132,096/512KB (bread) | 1037.4 ops/s 阈值 | 1.477 |
| lmbench | la-glibc | lmbench bw_mmap_rd open2close | 132,096/512KB (bread) | 187.021 ops/s 阈值 | 1.896 |
| lmbench | la-glibc | lmbench context switch 16:(microseconds) | —（内核主导） | 20,385 | 1.978 |
| lmbench | la-glibc | lmbench context switch 24:(microseconds) | —（内核主导） | 21,932 | 1.979 |
| lmbench | la-glibc | lmbench context switch 2:(microseconds) | —（内核主导） | 20,620 | 1.980 |
| lmbench | la-glibc | lmbench context switch 32:(microseconds) | —（内核主导） | 23,875 | 1.981 |
| lmbench | la-glibc | lmbench context switch 4:(microseconds) | —（内核主导） | 20,790 | 1.980 |
| lmbench | la-glibc | lmbench context switch 64:(microseconds) | —（内核主导） | 4,351,513 | 2.000 |
| lmbench | la-glibc | lmbench context switch 8:(microseconds) | —（内核主导） | 20,521 | 1.980 |
| lmbench | la-glibc | lmbench context switch 96:(microseconds) | —（内核主导） | 1,476,070 | 2.000 |
| lmbench | la-glibc | lmbench fs latency 0k create | —（内核主导） | 24573 ops/s 阈值 | 1.962 |
| lmbench | la-glibc | lmbench fs latency 0k remove | —（内核主导） | 30703 ops/s 阈值 | 1.980 |
| lmbench | la-glibc | lmbench fs latency 10k create | —（内核主导） | 11723 ops/s 阈值 | 1.967 |
| lmbench | la-glibc | lmbench fs latency 10k remove | —（内核主导） | 23688 ops/s 阈值 | 1.985 |
| lmbench | la-glibc | lmbench fs latency 1k create | —（内核主导） | 15130 ops/s 阈值 | 1.961 |
| lmbench | la-glibc | lmbench fs latency 1k remove | —（内核主导） | 255558 ops/s 阈值 | 1.834 |
| lmbench | la-glibc | lmbench fs latency 4k create | —（内核主导） | 13265 ops/s 阈值 | 1.964 |
| lmbench | la-glibc | lmbench fs latency 4k remove | —（内核主导） | 126595 ops/s 阈值 | 1.918 |
| lmbench | la-glibc | lmbench lat_mmap:(microseconds) | —（内核主导） | 2,054,500 | 1.991 |
| lmbench | la-musl | lmbench Pagefaults on /var/tmp/XXX:(microseconds) | —（内核主导） | 489,119 | 2.000 |
| lmbench | la-musl | lmbench Pipe bandwidth:(MB/sec) | —（内核主导） | 127.244 MB/s 阈值 | 1.949 |
| lmbench | la-musl | lmbench Pipe latency:(microseconds) | —（内核主导） | 70,955 | 1.970 |
| lmbench | la-musl | lmbench Process fork+/bin/sh -c:(microseconds) | —（内核主导） | 460,005,100 | 1.999 |
| lmbench | la-musl | lmbench Process fork+execve:(microseconds) | —（内核主导） | 1,002,167 | 1.948 |
| lmbench | la-musl | lmbench Process fork+exit:(microseconds) | —（内核主导） | 2,204,594 | 1.978 |
| lmbench | la-musl | lmbench Select on 100 fd's:(microseconds) | —（内核主导） | 28,028 | 1.956 |
| lmbench | la-musl | lmbench Signal handler installation:(microseconds) | —（内核主导） | 9,425 | 1.957 |
| lmbench | la-musl | lmbench Signal handler overhead:(microseconds) | —（内核主导） | 12,945 | 1.963 |
| lmbench | la-musl | lmbench Simple fstat:(microseconds) | —（内核主导） | 14,773 | 1.961 |
| lmbench | la-musl | lmbench Simple open/close:(microseconds) | —（内核主导） | 250,618 | 1.997 |
| lmbench | la-musl | lmbench Simple read:(microseconds) | —（内核主导） | 8,410 | 1.970 |
| lmbench | la-musl | lmbench Simple stat:(microseconds) | —（内核主导） | 212,628 | 1.996 |
| lmbench | la-musl | lmbench Simple syscall:(microseconds) | —（内核主导） | 4,625 | 1.972 |
| lmbench | la-musl | lmbench Simple write:(microseconds) | —（内核主导） | 8,438 | 1.977 |
| lmbench | la-musl | lmbench bw_mmap_rd mmap_only | 132,096/512KB (bread) | 1037.4 ops/s 阈值 | 1.477 |
| lmbench | la-musl | lmbench bw_mmap_rd open2close | 132,096/512KB (bread) | 187.021 ops/s 阈值 | 1.896 |
| lmbench | la-musl | lmbench context switch 16:(microseconds) | —（内核主导） | 20,385 | 1.972 |
| lmbench | la-musl | lmbench context switch 24:(microseconds) | —（内核主导） | 21,932 | 1.973 |
| lmbench | la-musl | lmbench context switch 2:(microseconds) | —（内核主导） | 20,620 | 1.982 |
| lmbench | la-musl | lmbench context switch 32:(microseconds) | —（内核主导） | 23,875 | 1.974 |
| lmbench | la-musl | lmbench context switch 4:(microseconds) | —（内核主导） | 20,790 | 1.981 |
| lmbench | la-musl | lmbench context switch 64:(microseconds) | —（内核主导） | 4,351,513 | 2.000 |
| lmbench | la-musl | lmbench context switch 8:(microseconds) | —（内核主导） | 20,521 | 1.981 |
| lmbench | la-musl | lmbench context switch 96:(microseconds) | —（内核主导） | 1,476,070 | 2.000 |
| lmbench | la-musl | lmbench fs latency 0k create | —（内核主导） | 24573 ops/s 阈值 | 1.958 |
| lmbench | la-musl | lmbench fs latency 0k remove | —（内核主导） | 30703 ops/s 阈值 | 1.977 |
| lmbench | la-musl | lmbench fs latency 10k create | —（内核主导） | 11723 ops/s 阈值 | 1.965 |
| lmbench | la-musl | lmbench fs latency 10k remove | —（内核主导） | 23688 ops/s 阈值 | 1.982 |
| lmbench | la-musl | lmbench fs latency 1k create | —（内核主导） | 15130 ops/s 阈值 | 1.959 |
| lmbench | la-musl | lmbench fs latency 1k remove | —（内核主导） | 255558 ops/s 阈值 | 1.811 |
| lmbench | la-musl | lmbench fs latency 4k create | —（内核主导） | 13265 ops/s 阈值 | 1.963 |
| lmbench | la-musl | lmbench fs latency 4k remove | —（内核主导） | 126595 ops/s 阈值 | 1.906 |
| lmbench | la-musl | lmbench lat_mmap:(microseconds) | —（内核主导） | 2,054,500 | 1.990 |
| lmbench | rv-glibc | lmbench Pagefaults on /var/tmp/XXX:(microseconds) | —（内核主导） | 489,119 | 2.000 |
| lmbench | rv-glibc | lmbench Pipe bandwidth:(MB/sec) | —（内核主导） | 127.244 MB/s 阈值 | 1.911 |
| lmbench | rv-glibc | lmbench Pipe latency:(microseconds) | —（内核主导） | 70,955 | 1.970 |
| lmbench | rv-glibc | lmbench Process fork+/bin/sh -c:(microseconds) | —（内核主导） | 460,005,100 | 1.995 |
| lmbench | rv-glibc | lmbench Process fork+execve:(microseconds) | —（内核主导） | 1,002,167 | 1.885 |
| lmbench | rv-glibc | lmbench Process fork+exit:(microseconds) | —（内核主导） | 2,204,594 | 1.977 |
| lmbench | rv-glibc | lmbench Select on 100 fd's:(microseconds) | —（内核主导） | 28,028 | 1.954 |
| lmbench | rv-glibc | lmbench Signal handler installation:(microseconds) | —（内核主导） | 9,425 | 1.943 |
| lmbench | rv-glibc | lmbench Signal handler overhead:(microseconds) | —（内核主导） | 12,945 | 1.961 |
| lmbench | rv-glibc | lmbench Simple fstat:(microseconds) | —（内核主导） | 14,773 | 1.978 |
| lmbench | rv-glibc | lmbench Simple open/close:(microseconds) | —（内核主导） | 250,618 | 1.997 |
| lmbench | rv-glibc | lmbench Simple read:(microseconds) | —（内核主导） | 8,410 | 1.971 |
| lmbench | rv-glibc | lmbench Simple stat:(microseconds) | —（内核主导） | 212,628 | 1.997 |
| lmbench | rv-glibc | lmbench Simple syscall:(microseconds) | —（内核主导） | 4,625 | 1.972 |
| lmbench | rv-glibc | lmbench Simple write:(microseconds) | —（内核主导） | 8,438 | 1.978 |
| lmbench | rv-glibc | lmbench bw_mmap_rd mmap_only | 132,096/512KB (bread) | 1037.4 ops/s 阈值 | 1.477 |
| lmbench | rv-glibc | lmbench bw_mmap_rd open2close | 132,096/512KB (bread) | 187.021 ops/s 阈值 | 1.898 |
| lmbench | rv-glibc | lmbench context switch 16:(microseconds) | —（内核主导） | 20,385 | 1.969 |
| lmbench | rv-glibc | lmbench context switch 24:(microseconds) | —（内核主导） | 21,932 | 1.972 |
| lmbench | rv-glibc | lmbench context switch 2:(microseconds) | —（内核主导） | 20,620 | 1.969 |
| lmbench | rv-glibc | lmbench context switch 32:(microseconds) | —（内核主导） | 23,875 | 1.974 |
| lmbench | rv-glibc | lmbench context switch 4:(microseconds) | —（内核主导） | 20,790 | 1.969 |
| lmbench | rv-glibc | lmbench context switch 64:(microseconds) | —（内核主导） | 4,351,513 | 2.000 |
| lmbench | rv-glibc | lmbench context switch 8:(microseconds) | —（内核主导） | 20,521 | 1.969 |
| lmbench | rv-glibc | lmbench context switch 96:(microseconds) | —（内核主导） | 1,476,070 | 2.000 |
| lmbench | rv-glibc | lmbench fs latency 0k create | —（内核主导） | 24573 ops/s 阈值 | 1.959 |
| lmbench | rv-glibc | lmbench fs latency 0k remove | —（内核主导） | 30703 ops/s 阈值 | 1.979 |
| lmbench | rv-glibc | lmbench fs latency 10k create | —（内核主导） | 11723 ops/s 阈值 | 1.960 |
| lmbench | rv-glibc | lmbench fs latency 10k remove | —（内核主导） | 23688 ops/s 阈值 | 1.984 |
| lmbench | rv-glibc | lmbench fs latency 1k create | —（内核主导） | 15130 ops/s 阈值 | 1.955 |
| lmbench | rv-glibc | lmbench fs latency 1k remove | —（内核主导） | 255558 ops/s 阈值 | 1.826 |
| lmbench | rv-glibc | lmbench fs latency 4k create | —（内核主导） | 13265 ops/s 阈值 | 1.956 |
| lmbench | rv-glibc | lmbench fs latency 4k remove | —（内核主导） | 126595 ops/s 阈值 | 1.913 |
| lmbench | rv-glibc | lmbench lat_mmap:(microseconds) | —（内核主导） | 2,054,500 | 1.993 |
| lmbench | rv-musl | lmbench Pagefaults on /var/tmp/XXX:(microseconds) | —（内核主导） | 489,119 | 2.000 |
| lmbench | rv-musl | lmbench Pipe bandwidth:(MB/sec) | —（内核主导） | 127.244 MB/s 阈值 | 1.911 |
| lmbench | rv-musl | lmbench Pipe latency:(microseconds) | —（内核主导） | 70,955 | 1.969 |
| lmbench | rv-musl | lmbench Process fork+/bin/sh -c:(microseconds) | —（内核主导） | 460,005,100 | 1.995 |
| lmbench | rv-musl | lmbench Process fork+execve:(microseconds) | —（内核主导） | 1,002,167 | 1.924 |
| lmbench | rv-musl | lmbench Process fork+exit:(microseconds) | —（内核主导） | 2,204,594 | 1.984 |
| lmbench | rv-musl | lmbench Select on 100 fd's:(microseconds) | —（内核主导） | 28,028 | 1.951 |
| lmbench | rv-musl | lmbench Signal handler installation:(microseconds) | —（内核主导） | 9,425 | 1.954 |
| lmbench | rv-musl | lmbench Signal handler overhead:(microseconds) | —（内核主导） | 12,945 | 1.961 |
| lmbench | rv-musl | lmbench Simple fstat:(microseconds) | —（内核主导） | 14,773 | 1.970 |
| lmbench | rv-musl | lmbench Simple open/close:(microseconds) | —（内核主导） | 250,618 | 1.997 |
| lmbench | rv-musl | lmbench Simple read:(microseconds) | —（内核主导） | 8,410 | 1.969 |
| lmbench | rv-musl | lmbench Simple stat:(microseconds) | —（内核主导） | 212,628 | 1.997 |
| lmbench | rv-musl | lmbench Simple syscall:(microseconds) | —（内核主导） | 4,625 | 1.971 |
| lmbench | rv-musl | lmbench Simple write:(microseconds) | —（内核主导） | 8,438 | 1.977 |
| lmbench | rv-musl | lmbench bw_mmap_rd mmap_only | 132,096/512KB (bread) | 1037.4 ops/s 阈值 | 1.477 |
| lmbench | rv-musl | lmbench bw_mmap_rd open2close | 132,096/512KB (bread) | 187.021 ops/s 阈值 | 1.898 |
| lmbench | rv-musl | lmbench context switch 16:(microseconds) | —（内核主导） | 20,385 | 1.970 |
| lmbench | rv-musl | lmbench context switch 24:(microseconds) | —（内核主导） | 21,932 | 1.972 |
| lmbench | rv-musl | lmbench context switch 2:(microseconds) | —（内核主导） | 20,620 | 1.970 |
| lmbench | rv-musl | lmbench context switch 32:(microseconds) | —（内核主导） | 23,875 | 1.974 |
| lmbench | rv-musl | lmbench context switch 4:(microseconds) | —（内核主导） | 20,790 | 1.970 |
| lmbench | rv-musl | lmbench context switch 64:(microseconds) | —（内核主导） | 4,351,513 | 2.000 |
| lmbench | rv-musl | lmbench context switch 8:(microseconds) | —（内核主导） | 20,521 | 1.970 |
| lmbench | rv-musl | lmbench context switch 96:(microseconds) | —（内核主导） | 1,476,070 | 2.000 |
| lmbench | rv-musl | lmbench fs latency 0k create | —（内核主导） | 24573 ops/s 阈值 | 1.956 |
| lmbench | rv-musl | lmbench fs latency 0k remove | —（内核主导） | 30703 ops/s 阈值 | 1.976 |
| lmbench | rv-musl | lmbench fs latency 10k create | —（内核主导） | 11723 ops/s 阈值 | 1.960 |
| lmbench | rv-musl | lmbench fs latency 10k remove | —（内核主导） | 23688 ops/s 阈值 | 1.982 |
| lmbench | rv-musl | lmbench fs latency 1k create | —（内核主导） | 15130 ops/s 阈值 | 1.953 |
| lmbench | rv-musl | lmbench fs latency 1k remove | —（内核主导） | 255558 ops/s 阈值 | 1.801 |
| lmbench | rv-musl | lmbench fs latency 4k create | —（内核主导） | 13265 ops/s 阈值 | 1.957 |
| lmbench | rv-musl | lmbench fs latency 4k remove | —（内核主导） | 126595 ops/s 阈值 | 1.902 |
| lmbench | rv-musl | lmbench lat_mmap:(microseconds) | —（内核主导） | 2,054,500 | 1.993 |
| libcbench | la-glibc | libc-bench b_malloc_big1 (0) (seconds) | ≈2,714,275 | 59,289,036 | 1.954 |
| libcbench | la-glibc | libc-bench b_malloc_big2 (0) (seconds) | ≈1,985,760 | 53,544,316 | 1.963 |
| libcbench | la-glibc | libc-bench b_malloc_bubble (0) (seconds) | ≈13,207,540 | 180,076,745 | 1.927 |
| libcbench | la-glibc | libc-bench b_malloc_sparse (0) (seconds) | ≈13,424,770 | 192,459,731 | 1.930 |
| libcbench | la-glibc | libc-bench b_malloc_thread_local (0) (seconds) | ≈42,427,320 | 48,494,892 | 1.125 |
| libcbench | la-glibc | libc-bench b_malloc_thread_stress (0) (seconds) | ≈42,470,405 | 48,162,745 | 1.118 |
| libcbench | la-glibc | libc-bench b_malloc_tiny1 (0) (seconds) | ≈3,415,230 | 7,093,162 | 1.519 |
| libcbench | la-glibc | libc-bench b_malloc_tiny2 (0) (seconds) | ≈2,454,175 | 5,405,022 | 1.546 |
| libcbench | la-glibc | libc-bench b_pthread_create_serial1 (0) (seconds) | ≈61,985 | 446,210,359 | 2.000 |
| libcbench | la-glibc | libc-bench b_pthread_createjoin_serial1 (0) (seconds) | ≈80,965 | 642,395,778 | 2.000 |
| libcbench | la-glibc | libc-bench b_pthread_createjoin_serial2 (0) (seconds) | ≈26,986,380 | 503,216,861 | 1.946 |
| libcbench | la-glibc | libc-bench b_regex_compile ("(a|b|c)*d*b") (seconds) | ≈25,507,160 | 44,129,612 | 1.422 |
| libcbench | la-glibc | libc-bench b_regex_search ("(a|b|c)*d*b") (seconds) | ≈8,391,000 | 41,625,626 | 1.798 |
| libcbench | la-glibc | libc-bench b_stdio_putcgetc (0) (seconds) | ≈273,891,625 | 383,911,484 | 1.287 |
| libcbench | la-glibc | libc-bench b_stdio_putcgetc_unlocked (0) (seconds) | ≈138,854,460 | 382,573,586 | 1.637 |
| libcbench | la-glibc | libc-bench b_string_memset (0) (seconds) | ≈7,856,120 | 12,656,682 | 1.379 |
| libcbench | la-glibc | libc-bench b_utf8_bigbuf (0) (seconds) | ≈741,545 | 18,488,901 | 1.960 |
| libcbench | la-glibc | libc-bench b_utf8_onebyone (0) (seconds) | ≈741,545 | 54,799,906 | 1.986 |
| libcbench | la-musl | libc-bench b_malloc_big1 (0) (seconds) | ≈5,718,855 | 59,289,036 | 1.904 |
| libcbench | la-musl | libc-bench b_malloc_big2 (0) (seconds) | ≈5,006,595 | 53,544,316 | 1.906 |
| libcbench | la-musl | libc-bench b_malloc_bubble (0) (seconds) | ≈16,651,450 | 180,076,745 | 1.908 |
| libcbench | la-musl | libc-bench b_malloc_sparse (0) (seconds) | ≈16,313,680 | 192,459,731 | 1.915 |
| libcbench | la-musl | libc-bench b_malloc_tiny1 (0) (seconds) | ≈2,862,260 | 7,093,162 | 1.596 |
| libcbench | la-musl | libc-bench b_malloc_tiny2 (0) (seconds) | ≈1,997,460 | 5,405,022 | 1.630 |
| libcbench | la-musl | libc-bench b_pthread_create_serial1 (0) (seconds) | ≈41,150 | 446,210,359 | 2.000 |
| libcbench | la-musl | libc-bench b_pthread_createjoin_serial1 (0) (seconds) | ≈83,755 | 642,395,778 | 2.000 |
| libcbench | la-musl | libc-bench b_pthread_createjoin_serial2 (0) (seconds) | ≈19,071,105 | 503,216,861 | 1.962 |
| libcbench | la-musl | libc-bench b_stdio_putcgetc (0) (seconds) | ≈184,152,665 | 383,911,484 | 1.520 |
| libcbench | la-musl | libc-bench b_stdio_putcgetc_unlocked (0) (seconds) | ≈154,151,715 | 382,573,586 | 1.597 |
| libcbench | la-musl | libc-bench b_string_memset (0) (seconds) | ≈9,423,830 | 12,656,682 | 1.255 |
| libcbench | rv-glibc | libc-bench b_malloc_big1 (0) (seconds) | ≈2,550,650 | 59,289,036 | 1.957 |
| libcbench | rv-glibc | libc-bench b_malloc_big2 (0) (seconds) | ≈1,815,050 | 53,544,316 | 1.966 |
| libcbench | rv-glibc | libc-bench b_malloc_bubble (0) (seconds) | ≈13,185,900 | 180,076,745 | 1.927 |
| libcbench | rv-glibc | libc-bench b_malloc_sparse (0) (seconds) | ≈13,299,650 | 192,459,731 | 1.931 |
| libcbench | rv-glibc | libc-bench b_malloc_thread_local (0) (seconds) | ≈43,653,950 | 48,494,892 | 1.100 |
| libcbench | rv-glibc | libc-bench b_malloc_thread_stress (0) (seconds) | ≈43,716,750 | 48,162,745 | 1.092 |
| libcbench | rv-glibc | libc-bench b_malloc_tiny1 (0) (seconds) | ≈3,789,800 | 7,093,162 | 1.466 |
| libcbench | rv-glibc | libc-bench b_malloc_tiny2 (0) (seconds) | ≈2,790,250 | 5,405,022 | 1.484 |
| libcbench | rv-glibc | libc-bench b_pthread_create_serial1 (0) (seconds) | ≈12,932,100 | 446,210,359 | 1.971 |
| libcbench | rv-glibc | libc-bench b_pthread_createjoin_serial1 (0) (seconds) | ≈19,562,950 | 642,395,778 | 1.970 |
| libcbench | rv-glibc | libc-bench b_pthread_createjoin_serial2 (0) (seconds) | ≈26,412,700 | 503,216,861 | 1.948 |
| libcbench | rv-glibc | libc-bench b_regex_compile ("(a|b|c)*d*b") (seconds) | ≈27,526,350 | 44,129,612 | 1.376 |
| libcbench | rv-glibc | libc-bench b_regex_search ("(a|b|c)*d*b") (seconds) | ≈8,487,250 | 41,625,626 | 1.796 |
| libcbench | rv-glibc | libc-bench b_stdio_putcgetc (0) (seconds) | ≈276,162,300 | 383,911,484 | 1.281 |
| libcbench | rv-glibc | libc-bench b_stdio_putcgetc_unlocked (0) (seconds) | ≈141,102,000 | 382,573,586 | 1.631 |
| libcbench | rv-glibc | libc-bench b_string_memset (0) (seconds) | ≈7,856,700 | 12,656,682 | 1.379 |
| libcbench | rv-glibc | libc-bench b_utf8_bigbuf (0) (seconds) | ≈363,000 | 18,488,901 | 1.980 |
| libcbench | rv-glibc | libc-bench b_utf8_onebyone (0) (seconds) | ≈363,000 | 54,799,906 | 1.993 |
| libcbench | rv-musl | libc-bench b_malloc_big1 (0) (seconds) | ≈3,702,450 | 59,289,036 | 1.938 |
| libcbench | rv-musl | libc-bench b_malloc_big2 (0) (seconds) | ≈3,185,950 | 53,544,316 | 1.940 |
| libcbench | rv-musl | libc-bench b_malloc_bubble (0) (seconds) | ≈25,613,350 | 180,076,745 | 1.858 |
| libcbench | rv-musl | libc-bench b_malloc_sparse (0) (seconds) | ≈25,446,600 | 192,459,731 | 1.868 |
| libcbench | rv-musl | libc-bench b_malloc_tiny1 (0) (seconds) | ≈6,667,050 | 7,093,162 | 1.060 |
| libcbench | rv-musl | libc-bench b_malloc_tiny2 (0) (seconds) | ≈3,836,200 | 5,405,022 | 1.290 |
| libcbench | rv-musl | libc-bench b_pthread_create_serial1 (0) (seconds) | ≈17,983,300 | 446,210,359 | 1.960 |
| libcbench | rv-musl | libc-bench b_pthread_createjoin_serial1 (0) (seconds) | ≈20,577,900 | 642,395,778 | 1.968 |
| libcbench | rv-musl | libc-bench b_pthread_createjoin_serial2 (0) (seconds) | ≈18,758,550 | 503,216,861 | 1.963 |
| libcbench | rv-musl | libc-bench b_stdio_putcgetc (0) (seconds) | ≈186,026,750 | 383,911,484 | 1.515 |
| libcbench | rv-musl | libc-bench b_stdio_putcgetc_unlocked (0) (seconds) | ≈161,008,150 | 382,573,586 | 1.579 |
| libcbench | rv-musl | libc-bench b_string_memset (0) (seconds) | ≈12,543,450 | 12,656,682 | 1.009 |
| iozone | la-glibc | iozone fwrite/fread 4 freaders (kb/sec) | — | 7123.18 kb/s 阈值 | 1.986 |
| iozone | la-glibc | iozone fwrite/fread 4 fwriters (kb/sec) | — | 3204.25 kb/s 阈值 | 1.993 |
| iozone | la-glibc | iozone pwrite/pread 4 pread readers (kb/sec) | — | 14183.61 kb/s 阈值 | 1.976 |
| iozone | la-glibc | iozone pwrite/pread 4 pwrite writers (kb/sec) | — | 3724.00 kb/s 阈值 | 1.994 |
| iozone | la-glibc | iozone pwritev/preadv 4 initial writers (kb/sec) | — | 3609.25 kb/s 阈值 | 1.995 |
| iozone | la-glibc | iozone pwritev/preadv 4 rewriters (kb/sec) | — | 8305.90 kb/s 阈值 | 1.988 |
| iozone | la-glibc | iozone random-read 4 initial writers (kb/sec) | — | 3401.72 kb/s 阈值 | 1.995 |
| iozone | la-glibc | iozone random-read 4 random readers (kb/sec) | — | 11082.03 kb/s 阈值 | 1.977 |
| iozone | la-glibc | iozone random-read 4 random writers (kb/sec) | — | 7140.81 kb/s 阈值 | 1.987 |
| iozone | la-glibc | iozone random-read 4 rewriters (kb/sec) | — | 7196.32 kb/s 阈值 | 1.989 |
| iozone | la-glibc | iozone read-backwards 4 initial writers (kb/sec) | — | 3331.39 kb/s 阈值 | 1.995 |
| iozone | la-glibc | iozone read-backwards 4 reverse readers (kb/sec) | — | 10743.42 kb/s 阈值 | 1.977 |
| iozone | la-glibc | iozone read-backwards 4 rewriters (kb/sec) | — | 4906.05 kb/s 阈值 | 1.993 |
| iozone | la-glibc | iozone stride-read 4 initial writers (kb/sec) | — | 3468.09 kb/s 阈值 | 1.995 |
| iozone | la-glibc | iozone stride-read 4 rewriters (kb/sec) | — | 7004.64 kb/s 阈值 | 1.990 |
| iozone | la-glibc | iozone stride-read 4 stride readers (kb/sec) | — | 11848.11 kb/s 阈值 | 1.975 |
| iozone | la-glibc | iozone write/read 4 initial writers (kb/sec) | — | 3524.04 kb/s 阈值 | 1.995 |
| iozone | la-glibc | iozone write/read 4 re-readers (kb/sec) | — | 13064.75 kb/s 阈值 | 1.977 |
| iozone | la-glibc | iozone write/read 4 readers (kb/sec) | — | 13135.64 kb/s 阈值 | 1.977 |
| iozone | la-glibc | iozone write/read 4 rewriters (kb/sec) | — | 7471.07 kb/s 阈值 | 1.989 |
| iozone | la-musl | iozone fwrite/fread 4 freaders (kb/sec) | — | 7123.18 kb/s 阈值 | 1.964 |
| iozone | la-musl | iozone fwrite/fread 4 fwriters (kb/sec) | — | 3204.25 kb/s 阈值 | 1.994 |
| iozone | la-musl | iozone pwrite/pread 4 pread readers (kb/sec) | — | 14183.61 kb/s 阈值 | 1.975 |
| iozone | la-musl | iozone pwrite/pread 4 pwrite writers (kb/sec) | — | 3724.00 kb/s 阈值 | 1.994 |
| iozone | la-musl | iozone pwritev/preadv 4 initial writers (kb/sec) | — | 3609.25 kb/s 阈值 | 1.994 |
| iozone | la-musl | iozone pwritev/preadv 4 rewriters (kb/sec) | — | 8305.90 kb/s 阈值 | 1.987 |
| iozone | la-musl | iozone random-read 4 initial writers (kb/sec) | — | 3401.72 kb/s 阈值 | 1.995 |
| iozone | la-musl | iozone random-read 4 random readers (kb/sec) | — | 11082.03 kb/s 阈值 | 1.980 |
| iozone | la-musl | iozone random-read 4 random writers (kb/sec) | — | 7140.81 kb/s 阈值 | 1.987 |
| iozone | la-musl | iozone random-read 4 rewriters (kb/sec) | — | 7196.32 kb/s 阈值 | 1.989 |
| iozone | la-musl | iozone read-backwards 4 initial writers (kb/sec) | — | 3331.39 kb/s 阈值 | 1.995 |
| iozone | la-musl | iozone read-backwards 4 reverse readers (kb/sec) | — | 10743.42 kb/s 阈值 | 1.980 |
| iozone | la-musl | iozone read-backwards 4 rewriters (kb/sec) | — | 4906.05 kb/s 阈值 | 1.992 |
| iozone | la-musl | iozone stride-read 4 initial writers (kb/sec) | — | 3468.09 kb/s 阈值 | 1.995 |
| iozone | la-musl | iozone stride-read 4 rewriters (kb/sec) | — | 7004.64 kb/s 阈值 | 1.989 |
| iozone | la-musl | iozone stride-read 4 stride readers (kb/sec) | — | 11848.11 kb/s 阈值 | 1.978 |
| iozone | la-musl | iozone write/read 4 initial writers (kb/sec) | — | 3524.04 kb/s 阈值 | 1.995 |
| iozone | la-musl | iozone write/read 4 re-readers (kb/sec) | — | 13064.75 kb/s 阈值 | 1.981 |
| iozone | la-musl | iozone write/read 4 readers (kb/sec) | — | 13135.64 kb/s 阈值 | 1.980 |
| iozone | la-musl | iozone write/read 4 rewriters (kb/sec) | — | 7471.07 kb/s 阈值 | 1.988 |
| iozone | rv-glibc | iozone fwrite/fread 4 freaders (kb/sec) | — | 7123.18 kb/s 阈值 | 1.986 |
| iozone | rv-glibc | iozone fwrite/fread 4 fwriters (kb/sec) | — | 3204.25 kb/s 阈值 | 1.992 |
| iozone | rv-glibc | iozone pwrite/pread 4 pread readers (kb/sec) | — | 14183.61 kb/s 阈值 | 1.977 |
| iozone | rv-glibc | iozone pwrite/pread 4 pwrite writers (kb/sec) | — | 3724.00 kb/s 阈值 | 1.993 |
| iozone | rv-glibc | iozone pwritev/preadv 4 initial writers (kb/sec) | — | 3609.25 kb/s 阈值 | 1.993 |
| iozone | rv-glibc | iozone pwritev/preadv 4 rewriters (kb/sec) | — | 8305.90 kb/s 阈值 | 1.985 |
| iozone | rv-glibc | iozone random-read 4 initial writers (kb/sec) | — | 3401.72 kb/s 阈值 | 1.994 |
| iozone | rv-glibc | iozone random-read 4 random readers (kb/sec) | — | 11082.03 kb/s 阈值 | 1.977 |
| iozone | rv-glibc | iozone random-read 4 random writers (kb/sec) | — | 7140.81 kb/s 阈值 | 1.985 |
| iozone | rv-glibc | iozone random-read 4 rewriters (kb/sec) | — | 7196.32 kb/s 阈值 | 1.987 |
| iozone | rv-glibc | iozone read-backwards 4 initial writers (kb/sec) | — | 3331.39 kb/s 阈值 | 1.994 |
| iozone | rv-glibc | iozone read-backwards 4 reverse readers (kb/sec) | — | 10743.42 kb/s 阈值 | 1.978 |
| iozone | rv-glibc | iozone read-backwards 4 rewriters (kb/sec) | — | 4906.05 kb/s 阈值 | 1.991 |
| iozone | rv-glibc | iozone stride-read 4 initial writers (kb/sec) | — | 3468.09 kb/s 阈值 | 1.994 |
| iozone | rv-glibc | iozone stride-read 4 rewriters (kb/sec) | — | 7004.64 kb/s 阈值 | 1.987 |
| iozone | rv-glibc | iozone stride-read 4 stride readers (kb/sec) | — | 11848.11 kb/s 阈值 | 1.975 |
| iozone | rv-glibc | iozone write/read 4 initial writers (kb/sec) | — | 3524.04 kb/s 阈值 | 1.994 |
| iozone | rv-glibc | iozone write/read 4 re-readers (kb/sec) | — | 13064.75 kb/s 阈值 | 1.978 |
| iozone | rv-glibc | iozone write/read 4 readers (kb/sec) | — | 13135.64 kb/s 阈值 | 1.968 |
| iozone | rv-glibc | iozone write/read 4 rewriters (kb/sec) | — | 7471.07 kb/s 阈值 | 1.987 |
| iozone | rv-musl | iozone fwrite/fread 4 freaders (kb/sec) | — | 7123.18 kb/s 阈值 | 1.958 |
| iozone | rv-musl | iozone fwrite/fread 4 fwriters (kb/sec) | — | 3204.25 kb/s 阈值 | 1.993 |
| iozone | rv-musl | iozone pwrite/pread 4 pread readers (kb/sec) | — | 14183.61 kb/s 阈值 | 1.976 |
| iozone | rv-musl | iozone pwrite/pread 4 pwrite writers (kb/sec) | — | 3724.00 kb/s 阈值 | 1.993 |
| iozone | rv-musl | iozone pwritev/preadv 4 initial writers (kb/sec) | — | 3609.25 kb/s 阈值 | 1.993 |
| iozone | rv-musl | iozone pwritev/preadv 4 rewriters (kb/sec) | — | 8305.90 kb/s 阈值 | 1.985 |
| iozone | rv-musl | iozone random-read 4 initial writers (kb/sec) | — | 3401.72 kb/s 阈值 | 1.994 |
| iozone | rv-musl | iozone random-read 4 random readers (kb/sec) | — | 11082.03 kb/s 阈值 | 1.976 |
| iozone | rv-musl | iozone random-read 4 random writers (kb/sec) | — | 7140.81 kb/s 阈值 | 1.985 |
| iozone | rv-musl | iozone random-read 4 rewriters (kb/sec) | — | 7196.32 kb/s 阈值 | 1.987 |
| iozone | rv-musl | iozone read-backwards 4 initial writers (kb/sec) | — | 3331.39 kb/s 阈值 | 1.994 |
| iozone | rv-musl | iozone read-backwards 4 reverse readers (kb/sec) | — | 10743.42 kb/s 阈值 | 1.977 |
| iozone | rv-musl | iozone read-backwards 4 rewriters (kb/sec) | — | 4906.05 kb/s 阈值 | 1.991 |
| iozone | rv-musl | iozone stride-read 4 initial writers (kb/sec) | — | 3468.09 kb/s 阈值 | 1.994 |
| iozone | rv-musl | iozone stride-read 4 rewriters (kb/sec) | — | 7004.64 kb/s 阈值 | 1.988 |
| iozone | rv-musl | iozone stride-read 4 stride readers (kb/sec) | — | 11848.11 kb/s 阈值 | 1.974 |
| iozone | rv-musl | iozone write/read 4 initial writers (kb/sec) | — | 3524.04 kb/s 阈值 | 1.994 |
| iozone | rv-musl | iozone write/read 4 re-readers (kb/sec) | — | 13064.75 kb/s 阈值 | 1.977 |
| iozone | rv-musl | iozone write/read 4 readers (kb/sec) | — | 13135.64 kb/s 阈值 | 1.976 |
| iozone | rv-musl | iozone write/read 4 rewriters (kb/sec) | — | 7471.07 kb/s 阈值 | 1.987 |
| iperf | la-glibc | iperf BASIC_TCP (Mbits/sec) | — | 796 Mbit/s 阈值 | 1.984 |
| iperf | la-glibc | iperf BASIC_UDP (Mbits/sec) | — | 393 Mbit/s 阈值 | 1.969 |
| iperf | la-glibc | iperf PARALLEL_TCP (Mbits/sec) | — | 1310.72 Mbit/s 阈值 | 1.979 |
| iperf | la-glibc | iperf PARALLEL_UDP (Mbits/sec) | — | 442 Mbit/s 阈值 | 1.979 |
| iperf | la-glibc | iperf REVERSE_TCP (Mbits/sec) | — | 792 Mbit/s 阈值 | 1.983 |
| iperf | la-glibc | iperf REVERSE_UDP (Mbits/sec) | — | 381 Mbit/s 阈值 | 1.969 |
| iperf | la-musl | iperf BASIC_TCP (Mbits/sec) | — | 796 Mbit/s 阈值 | 1.984 |
| iperf | la-musl | iperf BASIC_UDP (Mbits/sec) | — | 393 Mbit/s 阈值 | 1.969 |
| iperf | la-musl | iperf PARALLEL_TCP (Mbits/sec) | — | 1310.72 Mbit/s 阈值 | 1.979 |
| iperf | la-musl | iperf PARALLEL_UDP (Mbits/sec) | — | 442 Mbit/s 阈值 | 1.979 |
| iperf | la-musl | iperf REVERSE_TCP (Mbits/sec) | — | 792 Mbit/s 阈值 | 1.984 |
| iperf | la-musl | iperf REVERSE_UDP (Mbits/sec) | — | 381 Mbit/s 阈值 | 1.969 |
| iperf | rv-glibc | iperf BASIC_TCP (Mbits/sec) | — | 796 Mbit/s 阈值 | 1.985 |
| iperf | rv-glibc | iperf BASIC_UDP (Mbits/sec) | — | 393 Mbit/s 阈值 | 1.967 |
| iperf | rv-glibc | iperf PARALLEL_TCP (Mbits/sec) | — | 1310.72 Mbit/s 阈值 | 1.980 |
| iperf | rv-glibc | iperf PARALLEL_UDP (Mbits/sec) | — | 442 Mbit/s 阈值 | 1.975 |
| iperf | rv-glibc | iperf REVERSE_TCP (Mbits/sec) | — | 792 Mbit/s 阈值 | 1.984 |
| iperf | rv-glibc | iperf REVERSE_UDP (Mbits/sec) | — | 381 Mbit/s 阈值 | 1.967 |
| iperf | rv-musl | iperf BASIC_TCP (Mbits/sec) | — | 796 Mbit/s 阈值 | 1.984 |
| iperf | rv-musl | iperf BASIC_UDP (Mbits/sec) | — | 393 Mbit/s 阈值 | 1.967 |
| iperf | rv-musl | iperf PARALLEL_TCP (Mbits/sec) | — | 1310.72 Mbit/s 阈值 | 1.980 |
| iperf | rv-musl | iperf PARALLEL_UDP (Mbits/sec) | — | 442 Mbit/s 阈值 | 1.975 |
| iperf | rv-musl | iperf REVERSE_TCP (Mbits/sec) | — | 792 Mbit/s 阈值 | 1.984 |
| iperf | rv-musl | iperf REVERSE_UDP (Mbits/sec) | — | 381 Mbit/s 阈值 | 1.967 |
| netperf | la-glibc | netperf TCP_CRR (Trans. Rate/sec) | — | 390.53 阈值 | 1.989 |
| netperf | la-glibc | netperf TCP_RR (Trans. Rate/sec) | — | 2017.98 阈值 | 1.985 |
| netperf | la-glibc | netperf TCP_STREAM (Throughput 10^6bits/sec) | — | 79.75 阈值 | 1.967 |
| netperf | la-glibc | netperf UDP_RR (Trans. Rate/sec) | — | 2070.62 阈值 | 1.976 |
| netperf | la-glibc | netperf UDP_STREAM (Trans. Rate/sec) | — | 27.5 阈值 | 1.982 |
| netperf | la-musl | netperf TCP_CRR (Trans. Rate/sec) | — | 390.53 阈值 | 1.988 |
| netperf | la-musl | netperf TCP_RR (Trans. Rate/sec) | — | 2017.98 阈值 | 1.982 |
| netperf | la-musl | netperf TCP_STREAM (Throughput 10^6bits/sec) | — | 79.75 阈值 | 1.968 |
| netperf | la-musl | netperf UDP_RR (Trans. Rate/sec) | — | 2070.62 阈值 | 1.973 |
| netperf | la-musl | netperf UDP_STREAM (Trans. Rate/sec) | — | 27.5 阈值 | 1.982 |
| netperf | rv-glibc | netperf TCP_CRR (Trans. Rate/sec) | — | 390.53 阈值 | 1.988 |
| netperf | rv-glibc | netperf TCP_RR (Trans. Rate/sec) | — | 2017.98 阈值 | 1.982 |
| netperf | rv-glibc | netperf TCP_STREAM (Throughput 10^6bits/sec) | — | 79.75 阈值 | 1.960 |
| netperf | rv-glibc | netperf UDP_RR (Trans. Rate/sec) | — | 2070.62 阈值 | 1.973 |
| netperf | rv-glibc | netperf UDP_STREAM (Trans. Rate/sec) | — | 27.5 阈值 | 1.980 |
| netperf | rv-musl | netperf TCP_CRR (Trans. Rate/sec) | — | 390.53 阈值 | 1.988 |
| netperf | rv-musl | netperf TCP_RR (Trans. Rate/sec) | — | 2017.98 阈值 | 1.982 |
| netperf | rv-musl | netperf TCP_STREAM (Throughput 10^6bits/sec) | — | 79.75 阈值 | 1.962 |
| netperf | rv-musl | netperf UDP_RR (Trans. Rate/sec) | — | 2070.62 阈值 | 1.973 |
| netperf | rv-musl | netperf UDP_STREAM (Trans. Rate/sec) | — | 27.5 阈值 | 1.980 |
| cyclictest | la-glibc | cyclictest NO_STRESS_P1 (microseconds) | —（内核/计时主导） | 931,000 | 1.996 |
| cyclictest | la-glibc | cyclictest NO_STRESS_P8 (microseconds) | —（内核/计时主导） | 779,062 | 1.996 |
| cyclictest | la-glibc | cyclictest STRESS_P1 (microseconds) | —（内核/计时主导） | 655,000 | 1.920 |
| cyclictest | la-glibc | cyclictest STRESS_P8 (microseconds) | —（内核/计时主导） | 6,921,375 | 1.995 |
| cyclictest | la-musl | cyclictest NO_STRESS_P1 (microseconds) | —（内核/计时主导） | 931,000 | 1.998 |
| cyclictest | la-musl | cyclictest NO_STRESS_P8 (microseconds) | —（内核/计时主导） | 779,062 | 1.995 |
| cyclictest | la-musl | cyclictest STRESS_P1 (microseconds) | —（内核/计时主导） | 655,000 | 1.906 |
| cyclictest | la-musl | cyclictest STRESS_P8 (microseconds) | —（内核/计时主导） | 6,921,375 | 1.996 |
| cyclictest | rv-glibc | cyclictest NO_STRESS_P1 (microseconds) | —（内核/计时主导） | 931,000 | 1.996 |
| cyclictest | rv-glibc | cyclictest NO_STRESS_P8 (microseconds) | —（内核/计时主导） | 779,062 | 1.971 |
| cyclictest | rv-glibc | cyclictest STRESS_P1 (microseconds) | —（内核/计时主导） | 655,000 | 1.980 |
| cyclictest | rv-glibc | cyclictest STRESS_P8 (microseconds) | —（内核/计时主导） | 6,921,375 | 1.997 |
| cyclictest | rv-musl | cyclictest NO_STRESS_P1 (microseconds) | —（内核/计时主导） | 931,000 | 1.996 |
| cyclictest | rv-musl | cyclictest NO_STRESS_P8 (microseconds) | —（内核/计时主导） | 779,062 | 1.985 |
| cyclictest | rv-musl | cyclictest STRESS_P1 (microseconds) | —（内核/计时主导） | 655,000 | 1.973 |
| cyclictest | rv-musl | cyclictest STRESS_P8 (microseconds) | —（内核/计时主导） | 6,921,375 | 1.998 |
