<h1 align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/tile2token-dark.svg">
    <img src="assets/tile2token.svg" width="410" alt="Tile2Token — Tile · Flow · Token">
  </picture>
</h1>

<p align="center"><img src="assets/institutes.svg" width="500" alt="中国科学院信息工程研究所 · 中国科学院微电子研究所"></p>

<p align="center"><strong>面向大模型推理与 GPU 互联设计的跨层多粒度仿真器</strong></p>

<p align="center">
  <a href="README.md">English</a> · <strong>简体中文</strong>
  &nbsp; / &nbsp;
  <a href="https://lqf0624.github.io/Tile2Token/zh/">项目主页</a> ·
  <a href="#interconnects">新型互联</a> ·
  <a href="#start">快速开始</a> ·
  <a href="#experiment">复现实验</a> ·
  <a href="#trace">追踪依赖</a> ·
  <a href="MODELS.md">模型与验证</a> ·
  <a href="#cpp">C++ API</a>
</p>

**GPU 算完一个 Tile，就立刻发起通信，还是等几个 Tile 一起发？** Tile2Token 把这次选择放到同一条仿真时间线上，追踪它如何改变网络传输、首个 Token 的到达时间，以及后续每个 Token 的输出间隔。用一台 CPU 主机就能跑完下面的实验，无需 GPU 和模型权重。

<a name="interconnects"></a>
## 新型 GPU 互联怎样影响 Token 时延？

在拓扑中为不同网络域选择传输后端。计算 Tile 就绪后，集合通信向网络提交传输需求。传输完成事件解除下游依赖，进而改变首 Token 和后续 Token 的输出时间。可以固定模型、负载和并行策略，比较不同互联方案下的排队、通信完成时间和请求时延。

| 互联场景 | 后端 | 可观察的行为 |
| --- | --- | --- |
| 默认 CPU 示例 | 内置流级离散事件仿真（DES） | 链路争用、排队和完成反馈 |
| 纵向扩展 · Scale-Up Ethernet（SUE） | [SUE-Sim](BACKENDS.md#scale-up-with-sue-sim) | 单流接收完成，或通过在线步进保留相邻注入之间的在途状态 |
| 横向扩展 · Ultra Ethernet（UE） | [UE-Sim](BACKENDS.md#scale-out-with-ue-sim) | IPDC 分段、逐跳排队、序列化、传播与完成反馈 |
| 横向扩展 · Ultra Ethernet（UE） | [Soft-UE](BACKENDS.md#scale-out-with-soft-ue) | PDC 握手、发送窗口、ACK 与反压对传输进度的影响 |

**如何选用**　下方实验直接使用内置后端。v0.0.1 公开了外部网络客户端接口，运行 SUE-Sim、UE-Sim 或 Soft-UE 还需另备匹配的驱动、适配器及依赖。参见[接入要求与运行核验](BACKENDS.md)。

## 通信量相同，为什么首 Token 时延能减半？

一个合成请求，两张模拟 GPU。每次运行的 AllReduce 逻辑数据量都为 **12,160 字节**，只改变每次通信合并的计算块数量。

![三组仿真时间线。每组合并的 Tile 数从 1 增至 4，AllReduce 从 84 次减至 24 次，首 Token 时延从 93.97 微秒降至 46.05 微秒。](assets/token-timeline.svg)

蓝色条纹表示每次 AllReduce 的执行区间，绿色六边形标记每个 Token 的输出时刻。三行共用同一条时间轴，单位为微秒。

| 每组 Tile 数 | AllReduce 次数 | 首 Token 时延 TTFT（µs） | 平均输出间隔 TPOT（µs） | 端到端时延 E2E（µs） |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 84 | 93.97 | 61.16 | 277.44 |
| 2 | 44 | 61.98 | 45.16 | 197.47 |
| 4 | 24 | 46.05 | 37.18 | 157.58 |

**为什么这次合并更快？** 每组包含的 Tile 越多，通信可能要等更久才能拿齐输入，但发起集合通信的次数也更少。在这组链路配置下，后者的收益更大。三组都没有链路排队，AllReduce 执行时长之和从 168.97 降到 48.97 微秒，请求提前 119.86 微秒完成。操作之间的重叠与依赖决定了有多少时间最终体现在请求上。

以上是未经硬件校准的仿真结果。改变链路时延、缓冲区容量或竞争流量，最合适的分组大小也可能变化。

<a name="start"></a>
## 快速开始

在 Linux 上准备 CMake 3.16 及以上版本、Ninja、C++17 编译器和 Python 3.10 及以上版本。在解压后的源码根目录运行以下命令。无需初始化子模块或安装第三方 Python 包。

```sh
cmake -S . -B build -G Ninja
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$PWD/stage"
python3 -B -S scripts/run_cpu_examples.py --cli stage/bin/TileSimCLI --out run-01
```

打开 `run-01/summary.json` 查看四个场景。下表为请求指标的平均值，单位为微秒。TTFT 从请求到达算到首个 Token 输出，TPOT 是相邻输出 Token 的平均时间间隔，E2E 从请求到达算到完成。

| 场景 | 值得检查的执行行为 | TTFT | TPOT | E2E |
| --- | --- | ---: | ---: | ---: |
| Dense · TP2 | 两路张量并行，20 次 AllReduce | 38.00 | 37.18 | 149.53 |
| MoE · 两个请求 | 专家路由、18 次专家 Gate/Up 算子执行、跨设备收发与结果合并 | 70.44 | 50.32 | 171.07 |
| 固定 PD 分离 | Decode 等待 Prefill 设备传来 16,384 字节的 KV 数据 | 26.29 | 26.98 | 107.22 |
| Tile · TP2 | 80 次 Tile 级 AllReduce 和另外 4 次 AllReduce | 93.97 | 61.16 | 277.44 |

Tile 示例对应开头时间线的第一行，Dense 示例则按算子释放通信。MoE 与固定 Prefill/Decode 分离场景使用了不同的负载或设备放置，不能直接按表中时延给四种方案排名。

## 运行五个模型和两类集合通信

下列命令使用同一程序依次仿真 Qwen2.5-Math-7B、TinyLlama-1.1B、Mistral-7B、Qwen3-32B 和 Qwen3-30B-A3B，再执行 16 Rank 的 Ring AllGather 与 AllReduce。

```sh
python3 -B -S tools/validation/verify.py --cli stage/bin/TileSimCLI --out check-01
```

预设带有设备与运行时参数。Qwen3-32B 使用双卡 RTX PRO 6000，其他四个预设使用单卡 H100 PCIe。默认负载为合成请求，输出预测值和成本命中记录。提供同场景观测后可分别计算模型与集合通信保真度。

[模型参数与评分方法](MODELS.md) · [集合通信分块与计时](collectives/README.md) · [可选后端接入](BACKENDS.md)

<a name="experiment"></a>
## 复现分组实验

固定两层模型、16 个输入 Token、4 个输出 Token、两路张量并行、100 Gb/s 链路和 1 微秒链路时延。Prefill 和 Decode 中的注意力输出投影与前馈网络下投影都使用 8 × 16 的输出块。实验只改变 `communication_group_tiles`。

<details>
<summary><strong>完成快速开始后，展开运行三组对照</strong></summary>

命令会在 `run-01/inputs` 下生成新输入，把结果分别写入 `group-1`、`group-2` 和 `group-4`。重复实验时请换用新的输出目录。

```sh
python3 -B -S - <<'PY'
import json
import subprocess
import sys
from pathlib import Path

base = Path("run-01/inputs")
cfg = json.loads((base / "tile.json").read_text())
work = json.loads((base / "tile-workload.json").read_text())
print("tiles   calls   bytes    TTFT    TPOT     E2E  (µs)")
for n in (1, 2, 4):
    work["dense_execution"]["gemm_des"]["communication_group_tiles"] = n
    src = base / f"group-{n}-workload.json"
    src.write_text(json.dumps(work))
    cfg["source"]["path"] = str(src.resolve())
    spec = base / f"group-{n}.json"
    spec.write_text(json.dumps(cfg))
    out = Path(f"group-{n}")
    subprocess.run([sys.executable, "-B", "-S", "scripts/run_workload.py",
                    "--cli", "stage/bin/TileSimCLI", "--config", spec, "--out", out],
                   check=True, stdout=subprocess.DEVNULL)
    ops = json.loads((out / "evidence.json").read_text())["evidence"]["resource_operations"]
    ar = [op for op in ops if op["operation_kind"] == "allreduce"]
    row, = json.loads((out / "metrics.json").read_text())["request_metrics"]
    times = [row[k] / 1e6 for k in ("ttft_ps", "tpot_ps", "end_to_end_latency_ps")]
    print(f"{n:5} {len(ar):7} {sum(op['bytes'] for op in ar):7}", *(f"{t:7.2f}" for t in times))
PY
```

总次数包括上述两类投影之外的 4 次 AllReduce。每次归约的逻辑载荷只计一次，实际链路传输量还取决于集合通信算法和网络拓扑。

</details>

<a name="trace"></a>
## 沿一个请求看懂 Tile、Flow 和 Token

推理引擎先组织批次，再把模型调用展开成算子。选定的算子继续切分为 Tile。设备计算、KV 状态和通信通过离散事件共享仿真时间轴。只有所依赖的完成事件到达后，后续工作才具备执行条件。

| 观察对象 | 在 `group-1/` 中查看 | 要回答的问题 |
| --- | --- | --- |
| **Tile** · 计算 | `evidence.json` → `evidence.resource_operations` | 这次 AllReduce 在等哪些计算块完成？ |
| **Flow** · 互联 | `evidence.json` → `evidence.fabric.timeline` | 每个通信阶段何时开始、何时结束，是否发生排队？ |
| **Token** · 服务 | `runtime.json` → `events`，再看 `metrics.json` → `request_metrics` | 哪个 Token 的输出时刻发生变化，变化了多少？ |

选一条 Tile 级 `allreduce` 记录。将 `attributes.dependency_fragment_ids` 中的 JSON 字符串解析为数组，用 `fragment_id` 找到产生输入的计算块。再用该归约的 `operation_id` 匹配网络记录的 `collective_id`，最后按 `request_id` 找到 `decode_step` 事件。第一条就对应首个输出。原始字段后缀 `_ps` 表示皮秒，除以 1,000,000 即为微秒。

**粒度决定工作怎样拆，计时方法决定时间怎样推进。** Tile 描述一次能释放多少工作。分析模型估算服务时间，离散事件仿真（DES）按依赖推进资源占用、竞争和完成反馈。这个 CPU 示例在网络侧采用流级模型，无需逐包 Trace 或周期级仿真器。

<details>
<summary><strong>单独运行一个负载并核对输入来源</strong></summary>

```sh
python3 -B -S scripts/run_workload.py --cli stage/bin/TileSimCLI \
  --config docs/examples/platform_prototype/dense_input.json --out dense-02
```

配置指定负载和拓扑。`intake_report.json` 记录输入及程序摘要，`package/entry_trace.json` 保存进入仿真的负载，`validation.json` 说明证据可支持的结论。源码包不带 Git 元数据时，版本字段为空，建议同时记录压缩包摘要。

</details>

<a name="cpp"></a>
## C++ API

项目名为 Tile2Token。为兼容原有调用，CMake 包名、可执行程序和 C++ 命名空间分别沿用 `TileSim`、`TileSimCLI` 与 `TileSim::`。C++ 入口直接接收准备好的输入，完整 Trace 包的导入与校验请使用 CLI。

<details>
<summary><strong>构建独立 C++ 调用示例</strong></summary>

在源码根目录创建 `client` 目录，将以下两段分别保存为 `client/CMakeLists.txt` 和 `client/main.cpp`。

```cmake
cmake_minimum_required(VERSION 3.16)
project(Example LANGUAGES CXX)
find_package(TileSim 0.0.1 CONFIG REQUIRED)
add_executable(example main.cpp)
target_link_libraries(example PRIVATE TileSim::TileSim)
```

```cpp
#include <TileSim/Simulation.h>
#include <iostream>

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    TileSim::SimulationRequest request;
    request.run_id = "example";
    request.from_subsystem = TileSim::boundary::workload;
    request.to_subsystem = TileSim::boundary::fabric;
    request.trace_path = argv[1];
    request.topology_path = argv[2];
    request.fidelity_policy = "des";
    const auto result = TileSim::Simulator{}.run(request);
    std::cout << result.status << " " << result.error_code << " "
              << result.summary.runtime_event_count << " events" << std::endl;
    return result.status == "failed" ? 1 : 0;
}
```

完成快速开始后，在源码根目录执行以下命令。

```sh
cmake -S client -B client/build -G Ninja -DCMAKE_PREFIX_PATH="$PWD/stage"
cmake --build client/build
client/build/example run-01/dense/package/entry_trace.json run-01/dense/topology.json
```

这个合成场景预期输出 `partial validation_gaps_open 11 events`。请求已完成，实测校准证据仍有缺口。解释结果时请同时检查 `status`、`error_code` 和 `cause`。

若直接嵌入源码，可将 `find_package` 换成 `add_subdirectory(path/to/TileSim tilesim EXCLUDE_FROM_ALL)`，填入实际源码路径。两种方式都链接 `TileSim::TileSim`，旧目标 `TileSim::TileSimLib` 仍可使用。更新预览版时请重新编译调用方。

</details>

---

[贡献与 CPU 检查](CONTRIBUTING.md) · [依赖与参数来源](THIRD_PARTY.md) · [安全说明](SECURITY.md) · [版本记录](CHANGELOG.md)

**CPU 源码预览版 · 0.0.1**  ·  包含仿真核心、CLI 和合成示例。模型权重、实采 Trace、外部网络仿真器二进制和可选的周期级 RTL 不随包分发。代码采用 [Apache-2.0](LICENSE)。两所标识归各自权利人所有，详见 [NOTICE](NOTICE)。
