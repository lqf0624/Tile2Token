# CPU source dependencies

| Component | Use | Supplied by |
| --- | --- | --- |
| C++17, standard library, POSIX interfaces, Threads | Simulator and CLI | Linux toolchain and system |
| CMake 3.16+, Make or Ninja | Configure, build, install and test | Build environment |
| Python 3.10+ standard library | Input preparation, examples and checks | Host interpreter |
| Git | Optional source revision in receipts | Local checkout |
| Bash and Make | Standalone CI script | Linux host |
| [actions/checkout](https://github.com/actions/checkout) | CI checkout only | GitHub Actions, pinned by commit in the workflow |

The CPU examples need no Python package download, GPU runtime, model weights or external network simulator. The tree contains integration code for optional backends. External simulator implementations, drivers, Cycle RTL, and inference framework source distributions are excluded. Selecting an external program requires a separate installation and review of its terms.

## Hardware specifications

The [GPU catalog](profiles/gpu_specs.v1.json) records each source, section and access date. Entries are planning inputs tagged `spec_only`. They are distinct from model execution measurements.

- V100 PCIe 16/32 GB uses the [V100 application guide](https://www.nvidia.com/content/dam/en-zz/Solutions/Data-Center/tesla-product-literature/v100-application-performance-guide.pdf).
- A100 PCIe and SXM 80 GB use the [A100 data sheet](https://images.nvidia.com/data-center/a100/a100-datasheet.pdf).
- H100 PCIe and SXM 80 GB use the [Hopper architecture material](https://resources.nvidia.com/en-us-hopper-architecture). Check the per-entry notes on preliminary bandwidth figures before comparing configurations.

Vendor documents are linked, not bundled. The examples and CPU regression summaries use synthetic requests.

## Calibration and institutional assets

The [model presets](MODELS.md) contain numeric estimates, implementation settings and shape-dependent costs, including a projected LLMServingSim component profile for the RTX PRO 6000. The [collective presets](collectives/README.md) use NPKit-derived service costs and a fitted transport profile. The source data and third-party code are separate from these parameters. Retain the per-profile provenance and scope when publishing results.

The [Institute of Information Engineering](https://iie.cas.cn/jggk/xxbs/202511/t20251118_8013614.html) and [Institute of Microelectronics](https://ime.cas.cn/) marks are shown in their original proportions. The [notice](NOTICE) records both image sources. These marks are outside the software license.
