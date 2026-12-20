# Contributing to Tile2Token

Start with a small synthetic case that makes the behavior observable. In a pull request, include the input change, the predicted effect and a before/after result. For example, changing a communication group should change release times while conserving the logical payload. Follow the same request through the compute fragments, network completion and token events.

## Reproduce CI

On Linux, install a C++17 compiler, CMake 3.16 or newer, Make and Python 3.10 or newer. From this source snapshot run

```sh
bash tools/release/ci_cpu.sh
```

The check builds out of tree with two compile jobs, runs CTest and relocates the install. An external C++ project links both supported CMake targets. The current API must produce the same request metrics as the CLI for Dense, MoE, fixed PD and Tile. The four synthetic summaries in `tools/release/expected_cpu.json` also catch changes shared by both interfaces.

Keep implementation changes separate from formatting. Explain every intentional reference change using the corresponding events and units. Do not update a reference just to pass CI. Synthetic comparisons test reproducibility. Claims of hardware accuracy require a separate measurement protocol.

Use only material you have permission to share. Omit credentials, proprietary profiles, production prompts, model weights and original traces. List new dependencies and their source, version, license and offline behavior in [the dependency inventory](THIRD_PARTY.md).

Please follow the [community guidelines](CODE_OF_CONDUCT.md). Send sensitive findings through [private reporting](SECURITY.md).
