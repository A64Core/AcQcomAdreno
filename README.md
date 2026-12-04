# AcQcomAdreno

Qualcomm Adreno A6xx GPU, GMU, and GPU SMMU kernel extension for [A64Core](https://github.com/A64Core/A64CorePkg).

> [!WARNING]
> `AcQcomAdreno` is in early alpha development and is not yet finalized.

## Build

Requires macOS with Xcode / Command Line Tools and `make`.

```bash
make            # Build build/AcQcomAdreno.kext
make fmt-check  # Check code formatting
make clean      # Remove build/
```

## Credits

- [Linux](https://github.com/torvalds/linux) -- Qualcomm Adreno A6xx GPU/GMU/HFI (`drivers/gpu/drm/msm/adreno/a6xx_gpu.c`, `a6xx_gmu.c`, `a6xx_hfi.c`), SC8280XP GPUCC (`drivers/clk/qcom/gpucc-sc8280xp.c`), Command DB (`drivers/soc/qcom/cmd-db.c`), SCM / MDT loader (`drivers/firmware/qcom/qcom_scm.c`, `drivers/soc/qcom/mdt_loader.c`), and Qualcomm ARM SMMUv2 (`drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c`) register definitions and bring-up sequences (`GPL-2.0-only`).

## License

GNU General Public License v2.0 only (`GPL-2.0-only`). See [LICENSE](LICENSE).

The userspace ABI header [`include/AcAdrenoAbi.h`](include/AcAdrenoAbi.h) is dual-licensed under `GPL-2.0-only OR BSD-3-Clause`.
