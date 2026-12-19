# lk-plugin-builder

LoopKit Creator is a web plugin builder whose native export builds a VST3 plugin from a
`project-v1` JSON spec. This repository hosts the shared DSP core, the VST3 wrapper and a
CI build pipeline (GitHub Actions) that turns a spec into downloadable native plugins:

| Target | Runners | Output |
| --- | --- | --- |
| `win` | `windows-latest` | `<Name>.vst3/` (x86_64 VST3 bundle) |
| `mac` | `macos-latest` | `<Name>.vst3/` + `<Name>.component/` (AUv2, wraps the VST3) |

(placeholder — filled in once the pipeline is verified)
