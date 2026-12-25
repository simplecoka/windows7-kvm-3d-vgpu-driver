# windows7-kvm-3d-vgpu-driver

virtio-gpu（`viogpu3d`）WDDM 显示 miniport，目标平台 **Windows 7 SP1 x64** + QEMU `virtio-vga-gl`。

## 关键修复（本次）

驱动在 Win7 上此前会卡死：`DXGADAPTER::Initialize` → `RtlQueryRegistryValues` 查询
OpenGL ICD 注册表值失败，返回 `0xC0000034`（`STATUS_OBJECT_NAME_NOT_FOUND`），导致
适配器启动直接滚回（`StopDevice`），`DxgkDdiQueryAdapterInfo` 从未被调用。

根因：驱动没有注册 Win7 dxgkrnl 要求的 OpenGL ICD 值。

修复：在 `viogpu_adapter.cpp` 的 `VioGpuAdapter::SetRegisterInfo` 中，向
`PLUGPLAY_REGKEY_DRIVER`（= INF 的 `HKR`）补写：

| 值名 | 类型 | 值 |
|---|---|---|
| `UserModeDriverName` / `UserModeDriverNameWow` | REG_MULTI_SZ | `OPENGL32.DLL` |
| `OpenGLDriverName` / `OpenGLDriverNameWow` | REG_MULTI_SZ | `viogpu3d` |
| `OpenGLVersion` / `OpenGLVersionWow` | REG_DWORD | `0x10000` |
| `OpenGLFlags` / `OpenGLFlagsWow` | REG_DWORD | `0` |

验证：修复后 `QueryAdapterInfo`（QAI）被调用、`QueryDeviceDescriptor`/`QueryChildRelations`
（count=1 child）、`RecommendMonitorModes`/`IsSupportedVidPn`（VidPn 协商）、virtio-gpu 命令队列
（`QueueBuffer ret=0`）、`DdiQueryInterface` 真 GUID 均正常，无 `StopDevice`。

## 构建

- 工具链：WDK 7.1（`C:\WinDDK\7600.16385.win7_wdk.100208-1538`）
- 构建脚本：`build_viogpu3d.cmd`（WDK `build -cZ`）
- 产物：`objfre_win7_amd64\amd64\viogpu3d.sys`，用测试证书 `SignTool` 签名后拷入
  `C:\Windows\System32\drivers\viogpu3d.sys`