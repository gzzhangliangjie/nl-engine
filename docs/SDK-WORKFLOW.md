# SDK-WORKFLOW — 引擎发布与游戏消费流程（固化 2026-11-22）

> 拍板链（2026-11-22，M-GAME-EXIT）：①一游戏一 exe；②游戏代码整体拆出引擎仓、不能混在一起；③游戏只消费引擎**打包后的产物**，打包参数按游戏类型定制；④默认只带基础库，模块和第三方库按需添加。
> 本文档固化「引擎出包 → 游戏仓消费」的完整流程。首个实例：`E:\UE_STUDY_2026\gz-drive`（三游戏③广州驾驶）。

## 1. 角色与目录

| 角色 | 位置 | 职责 |
|---|---|---|
| 引擎仓 nl-engine | `E:\UE_STUDY_2026\nl-engine` | 构建 + 用 `tools/package.py --sdk` 出 SDK 包 |
| 游戏仓 gz-drive | `E:\UE_STUDY_2026\gz-drive` | 自持 `packaging.json`（打包定制参数），CMake 消费 `sdk/nl-engine/` 包，一游戏一 exe |

游戏仓源码树对引擎仓**零依赖**（不 include 引擎源码、不 add_subdirectory 引擎），只碰 SDK 包。

## 2. 全流程（四步）

### 第 1 步：引擎构建（出包前置）

```bat
:: 引擎仓根目录；主仓需 NL_BUILD_MAINREPO=1
set NL_BUILD_MAINREPO=1
scripts\build-m0.2.bat VULKAN
scripts\build-m0.2.bat DX12
```

- 字节码落 `build/<后端>/shaders/`（VULKAN=.spv，DX12=.dxil）；SDK 模式运行期 selftest 双目标都验，**包里两种字节码都要带**。
- 坑：DX12 旧树 `build/DX12` 有 dep 追踪 0x3 间歇挂（freetype/imgui TU 报「路径未找到」，编译本身没挂）——用后缀参数开全新树绕开：
  ```bat
  scripts\build-m0.2.bat DX12 sdkpkg    :: 构建树 build/DX12-sdkpkg
  ```

### 第 2 步：出 SDK 包（引擎仓，按游戏 manifest 定制）

```bash
python tools/package.py --sdk --backend both \
  --manifest <游戏仓>/sdk/nl-engine 用的 packaging.json 同路径 \
  --out <游戏仓>/sdk/nl-engine
# 示例（gz-drive）：
python tools/package.py --sdk --backend both \
  --manifest E:/UE_STUDY_2026/gz-drive/packaging.json \
  --out E:/UE_STUDY_2026/gz-drive/sdk/nl-engine
# DX12 用非默认树时改单后端： --backend dx12 --build-dir build/DX12-sdkpkg
```

- `--backend both`（2026-11-22 起推荐）：一次清空、双后端并装——`lib/<后端>/` 各 15 库 + `shaders/DX12|VULKAN` 齐备。**单后端重包会把另一后端洗掉**（11-22 事故：DX12 重包清空 VULKAN 字节码，游戏 VULKAN 构建 copy_directory 失败）。
- `lib/<后端>/` 分目录原因：nl_renderer 等按后端编译，双后端同名库互相顶掉（去重保先）→ VULKAN 链接拉进 DX12 obj 直接 LNK2019。
- 出包内容 = `include/`（公共头 nl/ 合并树 + thirdparty 头）+ `lib/<后端>/*.lib` + `shaders/<后端>/` + `assets/`（manifest 点名）+ `PACKAGE.md`（内容清单 + 引擎 commit）。
- fail-fast：缺文件/空目录一次性报齐，未写任何字节。
- 目标目录已存在会先清理再重建（幂等，可反复重出）。

### 第 3 步：游戏仓构建

```bat
:: 游戏仓根目录；一键 configure + build + selftest
scripts\build.bat DX12      :: 或 VULKAN
```

- 脚本自带 MSVC 14.38 + SDK 26100 环境（不依赖 vcvars），CMake 便携版路径内置。
- CMake 检查 `sdk/nl-engine/lib/<后端>/nl_core.lib` 存在，缺包直接 FATAL_ERROR 提示先出包（`--sdk --backend both` 一次双后端并装）。
- 构建末尾自动跑 `gz-drive.exe --selftest`（0=pass 1=runtime 2=usage，与引擎 game.exe 同契约）。

### 第 4 步：运行

```bat
build\DX12\gz-drive.exe --city data\cg2-m0 --roam
```

字节码由 CMake target `nl_sdk_shaders` 在每次构建时从 SDK 包同步到 `build/shaders/<后端>/`（满足 paths.hpp 两级向上探测口径），SDK 更新即生效。

## 3. packaging.json（游戏仓自持的打包定制参数）

必填键只有 `game`；`header_roots` 缺省走游戏仓自己声明。全键一览：

| 键 | 类型 | 说明 |
|---|---|---|
| `game` | str | 游戏名（包名/PACKAGE.md 用） |
| `header_roots` | [str] | 公共头根，repo 相对（引擎仓口径：`core/include`、`renderer/include`，两棵 nl/ 树合并进包 `include/`） |
| `modules` | [str] | 按需模块，见 §4 模块表；未知模块名 fail-fast |
| `extra_libs` | [str] | 逃生舱：未入表库直接点名（build 树相对路径） |
| `extra_includes` | [str] | 追加 thirdparty 头目录（名为 `include` 的目录用父名落位） |
| `header_files` | [[src,dst]] | 追加单文件头 |
| `vulkan_replace` | {} | VULKAN 后端换库映射（可覆盖内置规则） |
| `shaders` | "all" / [前缀] | 字节码全带或按产物前缀白名单 |
| `assets` | [{src,dst}] | 运行期资产（引擎仓相对 → 包内相对）；**游戏数据资产归游戏仓自带，不入引擎包** |

gz-drive 实例（`modules: [physics, audio, nav]`）：traffic 在 nl_core 内无额外库；`--nanite-city` 读 .nmesh 不碰 METIS 聚组（meshing 模块不用）。

## 4. 基础库 + 模块表（打包器内置，tools/package.py）

**基础库 SDK_BASE_LIBS（任何游戏都带，12 个）**：
`nl_renderer` / `nl_core` / `nvrhi` / `nvrhi_d3d12`（VULKAN 自动换 `nvrhi_vk`）/ `nl_spdlog` / `nl_imgui` / `nl_imgui_node_editor` / `nl_rmlui` / `nl_freetype` / `glfw3` / `DirectX-Headers` / `DirectX-Guids`

> imgui/node-editor/rmlui/freetype 在基础库里的原因：它们是 nl_renderer 单体库的对象面，链接闭包实证必需（game.exe 三次链接迭代确认），不是"可选 UI 模块"。

**基础头 SDK_BASE_INCLUDES**：`thirdparty/tinygltf`（json.hpp 平铺，Component.hpp 序列化面）、`thirdparty/glfw/include`（window.hpp 暴露 `<GLFW/glfw3.h>`）；**基础单文件头**：`nlohmann/json.hpp`（公共头/游戏 main.cpp 都可能 include）。

**按需模块 SDK_MODULES**：

| 模块 | 库 | 对应引擎子系统 |
|---|---|---|
| `physics` | Jolt.lib | nl/physics（载具/碰撞） |
| `audio` | nl_miniaudio.lib | nl/audio |
| `nav` | nl_recast.lib | nl/nav（**注意：城市场景 World 反序列化传递拉入 NavAgent/Crowd，用场景就要带**） |
| `meshing` | nl_metis.lib | LOD 聚组（仅烘焙用） |
| `net` | nl_enet.lib | nl/net |
| `jobs` | （taskflow 头） | nl/core/jobgraph.hpp |

## 5. 游戏仓 CMake 消费口径（照抄 gz-drive 模板）

- `CMAKE_CXX_STANDARD 17`（引擎铁律，独立仓必须自带——引擎根 CMake 的全局设置不会跟包走）。
- include 五目录：`sdk/include` + `include/tinygltf` + `include/glfw` + `include/taskflow`（jobs 模块才需要最后一个）。
- 链接闭包**顺序敏感**（消费方在前、被依赖库在后），与 packaging.json modules 一一对应；后端差异：DX12 追加 `nvrhi_d3d12 + d3d12 dxgi`，VULKAN 追加 `nvrhi_vk`。
- 系统补充库：`imm32 user32 gdi32 shell32`（glfw/nl_core 的 Win32 面）。
- 编译定义 `NL_BACKEND_NAME="<DX12|VULKAN>"`。
- `add_test(gz-drive-selftest ...)` 与引擎同契约。

## 6. 运行期路径契约（nl/core/paths.hpp，B1 拍板 2026-11-15）

双层解析：exe 相对目录优先（`bin/<后端>/exe` 两级向上找 `shaders/<后端>`、`assets/{models,meshlets}`），探测不到才回退编译期绝对路径。**发版运行包**（package.py 默认模式，bin+shaders+assets 整体快照）与**游戏开发树**（gz-drive 的 build/<后端>/ + CMake 同步字节码）都满足该口径。

## 7. 已实证记录（2026-11-22，M-GAME-EXIT）

- gz-drive 双后端全链路：出包（301 文件/345.6MiB/15 库）→ 编译链接 → selftest PASS → 城市渲染 86005 物体截图 rc=0 → 漫游模式 60 帧 rc=0。
- 模块按需性实证：只带 physics+audio 时链接暴露 67 个 Recast 未解析符号（World 反序列化传递拉入 NavAgent/Crowd），补 nav 即绿——按需模型真实生效。
- 引擎仓删 game/ 后 VULKAN 重配置+增量构建 rc=0；cases.json 守恒 663→645（退役 6 版 18 个调 game.exe 的用例）。

## 8. 踩坑清单（新增游戏立项前必读）

1. **先查再动手**：任何"新建工具"前先 glob `tools/` 与 `scripts/`——打包器曾误建平行轮子 `package_engine.py`，被点名「别搞俩工具」后归一并入 `package.py`。
2. **静态库 PRIVATE 链接 = LINK_ONLY 传播**：引擎仓内 target 只链 nl_core/nl_renderer 即可（CMake 自动传播），独立 SDK 手工链接必须点名全部传递闭包。
3. **公共头暴露 thirdparty 头是 SDK 隐需**：window.hpp→GLFW、Component.hpp→json.hpp、游戏代码→nlohmann——新增公共头引了 thirdparty 头时，同步检查 SDK_BASE_INCLUDES/HEADER_FILES。
4. **VULKAN 换库规则内置在打包器**（nvrhi_d3d12→nvrhi_vk），manifest 只在特殊库需要换时才写 `vulkan_replace`。
5. **DX12 旧树 0x3 坑**见 §2 第 1 步；新树产物用 `--build-dir` 指给打包器。
6. **游戏数据资产归游戏仓**（gz-drive 的 data/cg2-m0 46M、assets/audio 自带），引擎包只带引擎侧资产；引擎 assets/ 共 2.2G，绝不整体入游戏包。
