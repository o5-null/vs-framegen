# mpv "Total Cache" 的含义与控制

## 它是什么

stats 首页的 `Total Cache: 1.05 MiB (1.1 sec)` 不是配置里的缓存上限，而是**当前解复用器（demuxer）排在播放位置前面的真实字节数和时长**：

- 字节数 = `demuxer-cache-state` 的 `fw-bytes`（前向队列，源码见 `player/lua/stats.lua:721-731`）
- 时长 = `demuxer-cache-duration`

所以它随码率、协议、读取上限和当前填充状态实时变化；起播/seek 后会从很小重新增长。

## 默认值（mpv master，`demux/demux.c` 的 defaults 块）

| 选项 | 默认值 | 作用 |
|---|---|---|
| `--cache` | `auto` | 只对网络/慢速流启用缓存，本地文件不启用 |
| `--demuxer-max-bytes` | 150 MiB | 前向缓存字节上限（是否启用 cache 都作为 demuxer 队列上限） |
| `--demuxer-max-back-bytes` | 50 MiB | 已播数据保留量，影响回看/后退 seek |
| `--demuxer-readahead-secs` | **1.0 s** | 不启用 cache 时的读前时长上限（老版本默认 10 s） |
| `--cache-secs` | 极大值（约等于不限） | 启用 cache 时的读前时长上限，实际由 max-bytes 限制 |
| `--cache-on-disk` | `no` | 包数据写临时文件；统计报的是元数据大小，不是文件大小 |
| `--demuxer-hysteresis-secs` | 0（关闭） | 缓存降到剩余多少秒才继续预读，省电用 |

## 为什么本地文件只有约 1 MiB

本地 mkv 命中 `cache=auto` 的"非网络"分支 → 缓存关闭，demuxer 只按 `--demuxer-readahead-secs=1.0` 预读约 1 秒。

截图：1.05 MiB / 1.1 s ≈ 8.0 Mbit/s，正好是 1080p 番剧的码率。属于正常流水线缓冲，不是缓存异常。

## 为什么会出现 1 GiB / 10 MiB

- **1 GiB**：默认 150 MiB 到不了，必然是配置/整合包显式放大了 `demuxer-max-bytes`（如 `1G`），常见于网络流优化配置；也可能是 `cache=yes` 让本地文件也走大缓存。
- **10 MiB**：
  - 老版本 mpv 的 `demuxer-readahead-secs=10`，10 s × 低码率；
  - 网络流刚起播还没填满；
  - 配置了较小的 `cache-secs`（如 10 s）；
  - 本地高码率文件：1 s × ~80 Mbit/s。
- 同一文件不同时刻数值也会不同：缓存是动态填充的。

## 怎么控制

```conf
# 本地文件也缓存（一般没必要）
cache=yes
demuxer-max-bytes=512MiB
demuxer-max-back-bytes=128MiB

# 网络流更抗卡顿
cache=yes
demuxer-max-bytes=1GiB
cache-secs=60

# 关掉缓存
cache=no
```

另外 `--cache-on-disk=yes` 可把包数据放磁盘，降低内存占用，但 `Total Cache` 统计的是元数据大小，不能用它判断磁盘缓存文件有多大。
