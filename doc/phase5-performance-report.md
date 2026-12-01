# P5-C / 三模式 GPU 性能基准报告

状态：**证据不足（`performance_gain_valid = false`）**。本报告只记录实测数据；
没有实测支撑的项一律记 null，不用 CPU 时间代替 GPU 时间。

## 1. 被测配置

| 项 | 值 |
|----|----|
| 示例 | `GPUModelChessboard`（10×10 棋盘模板） |
| 分辨率 | 1280×720 |
| 相机 | `CB_STATIC=1`（冻结） |
| 定帧 | `CB_FRAMES=60`（有限帧） |
| 采集 | `CB_HZB_BENCH=1`，最近 `CB_HZB_BENCH_SAMPLE`（默认 8）个 profiler 帧按 pass 求均值 |
| 设备 | AMD Radeon RX 6700 XT |
| 后端 | Vulkan |

复跑：

```powershell
python tools/hzb-acceptance/bench.py --frames 60 --json build/bench.json
```

## 2. 实测结果

### 2.1 `ULRE_HZB_MODE=off`：有数据

`bench.py` 与示例直接输出的原始行一致（`sample=3`，即 profiler 历史只回收了 3 帧）：

```
[HZB_BENCH] mode=off frames=60 sample=3 total_gpu_ms=0.1197 passes=3
[HZB_BENCH] pass=ShadowCull  gpu_ms=0.0307 fragments=0      compute=40960 task=0 mesh=0
[HZB_BENCH] pass=MainCull    gpu_ms=0.0379 fragments=0      compute=40960 task=0 mesh=0
[HZB_BENCH] pass=ForwardPass gpu_ms=0.0511 fragments=337648 compute=0     task=0 mesh=0
```

### 2.2 `single` / `two_phase`：无数据

```
[HZB_BENCH] unavailable mode=single    reason=no_gpu_history
[HZB_BENCH] unavailable mode=two_phase reason=no_gpu_history
```

两者均 `exit=0`（渲染正常），但 `GpuQueryProfiler` 的历史队列在 HZB 模式下从未
被填充 ⇒ 取不到任何 pass 的 GPU 毫秒数。

## 3. 结论

| 指标 | 值 | 说明 |
|------|----|------|
| `T_off.total_gpu_ms` | 0.1197 ms | 3 帧均值 |
| `T_single.total_gpu_ms` | null | `no_gpu_history` |
| `T_two_phase.total_gpu_ms` | null | `no_gpu_history` |
| `NetGain = T_single - T_two_phase` | null | 缺两边 |
| two_phase fragment 降幅 | null | 缺两边 |
| `performance_gain_valid` | **false** | 见上 |

因此：

- 无法宣称 two-phase 带来 GPU 收益，也**不能**宣称退化（没有对照数据）；
- `HZBProductionEvidenceBaseline.generated.h` 保持五项全 `false`；
- 默认模式继续 `Single`（见 `doc/phase5-acceptance-summary.md`）。

## 4. 后续项（未在本阶段实施）

1. 查清 `GpuQueryProfiler` 在 HZB 模式下历史不填充的原因（HZB 的额外 compute
   提交路径/围栏与 `ReadResults` 的回收顺序最可疑），这是三模式对拍的前置条件。
2. 修好后再跑 `bench.py`，把 `T_single`/`T_two_phase` 与 fragment 降幅写进本报告，
   达到 `NetGain > 0` 才允许把 `performance_gain_valid` 置 true。
3. 冷却/重复次数：目前是单次 60 帧；正式定量需要多次重复取中位数。
