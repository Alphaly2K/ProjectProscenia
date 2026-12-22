# Proscenia 项目硬性约束（Project Constraints）

本文档记录 `proscenia` 自立项起生效的硬性工程与合规约束，用于保证架构可演进、依赖可替换、源码可追溯。

## 1. 脚本运行时与引擎核心弱耦合（可热替换约束）

- **唯一边界**：脚本解释/执行层与引擎核心层之间只允许通过纯 **C11 ABI**（`include/proscenia/script_abi/proscenia_script_host.h`）通信。
- **依赖方向（由 CMake 链接规则强制约束）**：
  - `proscenia_script_abi`：零外部依赖、零 C++ 依赖、零引擎头文件依赖；必须能通过纯 C11 编译检查。
  - `proscenia_engine`：只依赖 `proscenia_core`、`proscenia_assets`、`proscenia_script_abi`，**严禁** `#include` 或链接任何具体脚本虚拟机（LeanCLR / Mono / CoreCLR / Blink / Mock）。
  - `proscenia_backend_*`：只依赖 `proscenia_script_abi`，**严禁**依赖 `proscenia_engine` 内部数据结构；所有跨界对象一律使用不透明句柄（`uint64_t`）和带标签的值类型（`proscenia_value_t`）。
- **ABI 版本演进**：所有暴露给外部后端的结构体携带 `abi_version` 与 `struct_size` 字段；新增能力只能通过追加函数指针字段或新 ABI 版本号扩展，不得静默破坏现有字段布局。
- **渲染与音频同理**：引擎核心通过 `RenderBackend` 与 `AudioBackend` 抽象接口工作，禁止在核心逻辑中直接耦合 Metal / Vulkan / OpenAL / AVAudioEngine。

## 2. 移动端无 JIT 优先（No-JIT First）

- 目标发布环境（尤其是 iOS App Store）禁止动态生成并执行机器码（禁止依赖 `RWX` 内存、`MAP_JIT`、`mprotect(..., PROT_EXEC)` 或运行时动态库重签名）。
- `proscenia_script_host_config_t.forbid_jit` 默认为 `1`。任何后端在 `forbid_jit != 0` 且自身无法以解释/AOT 混合模式运行时，必须显式返回 `PROSCENIA_SCRIPT_ERR_JIT_FORBIDDEN`。
- 资产解析、Shader 转换和纹理转码均须支持端上离线或按需无 JIT 执行。

## 3. 源码可追溯与合规策略（类 Wine 原则）

考虑到项目会借助 AI 辅助开发（现有通用模型训练集可能包含公开资料），我们不空谈形式主义的“物理隔绝双团队 Clean-Room”，而是采用 **类 Wine 的可追溯原则**：

- **明确禁止项**：
  1. 绝不引入或分发任何 Unity 官方闭源二进制（`UnityFramework`、`UnityPlayer.dll/.dylib`、`libunity.so`、`unity default resources`、官方编译版 `UnityEngine.*.dll` 等）。
  2. 开发过程中**绝不主动查阅、复制、翻译或粘贴** `UnityCsReference`（Unity Reference Only 协议）源码，也不反汇编 Unity 官方 Player 二进制抄实现。
  3. 绝不内置受版权保护的商业游戏资源。
- **可追溯开发流程**：
  - 实现兼容语义时，尽量遵循 **公开官方文档 / 自建最小测试工程的黑盒观测 → 自动化测试断言 → 独立实现**。
  - 在关键兼容性行为（如 fake-null、`Destroy` 延迟时机、`PlayerLoop` 执行顺序、`SerializedFile` 格式差异）的注释或提交记录中标注行为依据（公开文档概念 / 测试编号）。
- **开源许可台账**：
  - 任何引入的第三方代码/库（无论 MIT、Apache-2.0、BSD 还是 ISC）**必须在合并同一提交内**登记到 `THIRD_PARTY_NOTICES.md`，附版本号、来源与完整许可证文本（例如若后续引入 Blink，必须完整保留 ISC 声明）。

## 4. 跨版本与多平台中立

- 资产格式解析层（`src/assets/`）必须基于显式版本解析（`UnityVersion`、`SerializedFile` format version、`TypeTree`），严禁把某一单一 Unity 版本的偏移或字段布局硬编码进引擎核心。
- 首批兼容目标：**Windows 64 位 Unity Mono 包**（`.assets` / `level*` / `data.unity3d` / `Managed/*.dll`）；后续再评估 IL2CPP 线（如 Blink + `il2cpp_*` C API 宿主后端，作为独立 `proscenia_backend_*` 接入，不污染引擎核心）。
- 核心代码使用标准 C++20（ABI 头文件为 C11），首先保证 macOS 开发机可无图形依赖全量跑通 `ctest`，随后接入 iOS（Metal）与 Android。

## 5. 脚本后端选型验证约束

在正式锁定 `LeanCLR` 还是 `Mono FullAOT + Interpreter` 作为默认 Mono 线后端之前，必须通过 `docs/script_backend_poc_checklist.md` 中列出的实测检查（老 Unity BCL 兼容性、BCL AOT 可用性、多线程与 GC、反射/泛型/Json.NET、P/Invoke 封送）。无论最终选定哪个后端，另一方及 Mock 后端都应能通过同一个 `proscenia_script_host.h` 无缝切换。
