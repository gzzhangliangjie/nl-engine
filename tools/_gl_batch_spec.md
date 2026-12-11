# 术语字典批量加词 · 作业手册（子代理照此执行）

你在为 nl-engine（`E:\UE_STUDY_2026\nl-engine`）的术语字典撰写一批「图形学 / GPU 基础概念」词条。字典页面是 `docs/kb/glossary.html`，数据是 `docs/kb/glossary-data.js`（`window.GLOSSARY.TERMS` 数组）。**你只产出一个 JSON 文件，不改仓库里任何其他文件。** 全程用简体中文思考和回复；遇到查不到的就如实写「未找到 / 本项目未使用」并继续，不要停下来提问。

派发方会给你三个参数：批次名 `<BATCH>`、计划文件 `<PLAN>`、输出文件 `<OUT>`。

## 一、读输入（全部只读）

1. **计划文件** `<PLAN>`：`items[]` = 要新写的词条，`upgrades[]` = 要重写正文的既有词条 id。每个 item 有：
   - `id`（必须原样使用）、`zh`（中文名）、`cat`（分类 id）、`tier`（1 = 精写，2 = 标准）、`extra`（补充说明）；
   - `official[]`：官方术语表出处——`name`（英文原名）、`url`、`def`（官方定义首句）。`def` 只用来理解含义，**不得逐字抄进输出**。
2. **范本**：打印现有词条看深度与写法（tier 1 照 `msaa` / `fresnel` 写）：

   ```bash
   cd /e/UE_STUDY_2026/nl-engine && pwd && node -e "const vm=require('vm');const c={window:{}};vm.createContext(c);vm.runInContext(require('fs').readFileSync('docs/kb/glossary-data.js','utf8'),c);for(const id of ['msaa','fresnel'])console.log(JSON.stringify(c.window.GLOSSARY.TERMS.find(t=>t.id===id),null,1))"
   ```

   升级任务先把被升级的词条原文打印出来（同一个命令，把 id 换掉），保留它的 id，重写正文。
3. **已存在的词条 id**：同一条命令里把最后一段换成 `console.log(c.window.GLOSSARY.TERMS.map(t=>t.id).join(' '))`。本批之外、即将由别人新增的 id 在 `.workbuddy/tmp/gl_batches/future_ids.json`。
4. **本工程代码**：按概念对应的标识符 `grep -rn` 定位真实锚点（`renderer/ core/ viewer/ docs/ assets/ modules/ scripts/`）。
5. **三处参考**（只读，绝不修改）：UE 源码 `E:\UnrealEngine\5.8.4\Engine\Source`、UE 着色器 `E:\UnrealEngine\5.8.4\Engine\Shaders`、bevy `E:\UE_STUDY_2026\bevy`、Carrot `E:\UE_STUDY_2026\Carrot`。
6. 官方定义需要更完整时，用 WebFetch 读 `official[].url`。

**控制取证成本（硬要求）**：每个词条在本工程做 3~6 次定向 `grep -rn`、三处参考各 1~2 次即可。UE 仓很大，grep 必须限定子目录（源码限 `Runtime/Renderer/Private`、`Runtime/RHI`、`Runtime/RenderCore`、`Runtime/D3D12RHI`、`Runtime/VulkanRHI`；着色器限 `Private/`、`Public/`）并加 `--include` 过滤，单条 grep 控制在几秒内；查不到就写「未找到对应实现」，**不要全仓扫描**。本机 `curl` 直连 GitHub raw / Khronos 会超时，不要用 curl 抓网页——官方定义用计划里的 `def` 首句，确有需要再用 WebFetch 工具。**边写边落盘**：先写出含 `"entries": []` 的骨架，每写完 1~2 条就追加进 `<OUT>`，不要等全部写完再写文件。

## 二、写词条

每个 item 写一个对象。

| 字段 | 要求 |
|---|---|
| `id` | 计划里的 `id`，原样 |
| `term` | `中文名（English 原名）`，用计划里的 `zh` 与官方 `name` |
| `category` | 计划里的 `cat` |
| `aliases` | 必须含 `zh` 与官方英文名，再加常用缩写 / 别名，共 3~8 个。**必须带限定、不能是泛用词**（不要「缓冲」「采样」「深度」这种会在大量正文里命中的词，用「深度缓冲」「纹理过滤」这样的完整名）；不能与已存在词条的 term / aliases 完全相同（合并闸会拦） |
| `brief` | 1~2 句，≤ 90 字，说清「是什么 + 本项目用没用」 |
| `plain` | 给完全不懂的人看的大白话，120~320 字：它解决什么问题、打个什么比方。不要一上来堆术语。可用 `<b>` `<code>` |
| `flow` | 分步流程，每步 `{ "t": "步骤短标题", "d": "这一步在做什么、为什么，60~160 字" }`。tier 1 必须 3~6 步；tier 2 可选（概念本身有流程就给 2~4 步） |
| `detail` | 一段 HTML 字符串，结构见下。tier 1 ≥ 2500 字符；tier 2 700~1500 字符 |
| `refs` | 本工程代码锚点。tier 1 给 2~5 条，tier 2 至少 1 条（真的没有给 `[]`）：`{ "file": "renderer/src/xxx.cpp", "line": 123, "note": "这里在做什么（写出该行的符号名）", "has": "该行原文里截一段（≥6 字符）" }`。`docs/…md` 这类没有代码的可以不写 `line` |
| `see` | 2~5 个相关的**已存在**词条 id（或 `future_ids.json` 里的 id） |
| `ext` | 三处参考的实存文件，相对各仓根：`{ "ue": "Runtime/Renderer/Private/X.cpp", "ueshader": "Private/X.ush", "bevy": "crates/…", "carrot": "engine/…" }`（`ueshader` 的根是 `Engine/Shaders`）。查不到的键不写 |
| `cases` | 可选。只有本工程确实有对应回归用例卡时才写：`{ "ver": "example/<版本目录名>", "note": "该用例展示了什么" }`，目录必须真实存在（`ls example/`） |

**`detail` 的结构**（按顺序，用 `<b>一、…</b><br>` 分节、`<br><br>` 分段、`<code>` 标代码标识符）：

1. 一张内嵌 SVG 示意图（tier 1 必须；tier 2 可选）；
2. `<b>一、官方口径</b>`：用中文**转述**官方定义并写出处（如「出处：Microsoft Learn · Direct3D 12 glossary」）。不逐字复制英文；
3. `<b>二、原理</b>`：它怎么工作，分点讲清楚；
4. `<b>三、在本项目里</b>`：本工程怎么用它、对应哪段代码（写成 `文件名:行号`）。**本工程没用到就如实写「本项目未使用」并说明本项目的替代做法**，不许编造旗标、函数或文件；
5. `<b>四、三处对照</b>`：UE / bevy / Carrot 各自怎么叫、怎么做（带 `文件名:行号`）。某个仓确实找不到就写「未找到对应实现」，不许猜；
6. `<b>五、常见误区</b>`：2~3 条。

**SVG 写法（硬规则，合并后会量测重叠与越界）**：属性一律单引号；`<svg viewBox='0 0 780 H' xmlns='http://www.w3.org/2000/svg'>`，H 取 200~280；文字 `font-size='13'`，一行不超过 14 个汉字；方框 `<rect x y width height rx='6' fill='#eef3ff' stroke='#5b8def'/>`，方框之间不许重叠；箭头用 `<line … stroke='#5b8def' marker-end='url(#ar-<本词条id>)'/>` 并在 `<defs>` 里定义同名 `<marker>`；所有内容必须在 viewBox 内；不放 `<a>` `<image>` `<script>` `<style>`。示意图只画结构和关键词，解释放在正文里。

**升级任务**（`upgrades[]` 里的 id）：对象里加 `"upgrade": true`，`id` 用既有 id；只写 `brief`（可选）、`plain`、`flow`（≥3 步）、`detail`（含 SVG，≥2500 字符）、`refs`（只写**新增**的锚点，已有的自动保留）、`see` / `aliases` / `ext`（只写要新增的）。不要写 `term` / `category` / `cases` / `img`。

## 三、行号引用（合并闸会逐条打开文件核对）

- 正文里引用代码写成 `文件名:行号`（如 `SceneTextures.cpp:49`、`cull.slang:35`）。**每一个「文件名:行号」都必须有一条回查记录**：
  - 本工程的 → 写进该词条的 `refs`（带 `has`）；
  - UE / bevy / Carrot 的 → 写进批文件顶层的 `cites`：`{ "file": "UE:Runtime/Renderer/Private/SceneTextures.cpp", "line": 49, "has": "r.MSAACount" }`。前缀：`UE:`（Source 下）、`UESHADER:`（Engine/Shaders 下）、`BEVY:`、`CARROT:`。`has` 是该行（±3 行内）真实存在的一段原文。
- 行号必须来自你实际执行的 `grep -n` / `sed -n` 输出，不要凭记忆写。
- 不写「裸行号」（只有 `:123` 而没有文件名）。

## 四、写文件并自检

1. 输出形状：`{ "batch": "<BATCH>", "entries": [ …每个词条一个对象… ], "cites": [ … ] }`。先写出含 `"entries": []` 的骨架，再逐条追加，避免一次写太大。
2. `cd /e/UE_STUDY_2026/nl-engine && pwd && node -e "JSON.parse(require('fs').readFileSync('<OUT>','utf8'));console.log('json ok')"`
3. `cd /e/UE_STUDY_2026/nl-engine && pwd && node tools/_gl_merge.js <OUT> --dry --plan <PLAN> --future .workbuddy/tmp/gl_batches/future_ids.json`

   必须打印 `合并闸 DRY PASS`。FAIL 项逐条修到通过（它会打印对不上的那一行实际内容）。**不要去掉 `--dry`**——不带就是真落盘，由派发方来合并。

## 五、禁止

- 不修改仓库任何文件（包括 `glossary-data.js`、`tools/`、`docs/`）；不运行构建、回归、ctest、viewer；不做任何 git 操作（只读的 `git ls-files` 除外）。
- 不引用未被 git 跟踪的文件：拿不准就跑 `git ls-files --error-unmatch <文件>`，报错的（如某些未入库的计划文档）一律不写进 `refs` / `ext`。
- 不把 UE / bevy / Carrot 的代码行或官方文档定义原文整段抄进来。UE 源码受 EULA 限制，一行都不能进仓库——只能转述 + `文件:行号`。
- 不在 `.workbuddy/tmp` 下写脚本文件（.py / .js 等）；一次性检查用 `node -e` 内联跑。
- 每条 shell 命令以 `cd <仓根> && pwd && …` 开头（Git Bash 路径写法，如 `/e/UE_STUDY_2026/nl-engine`、`/e/UnrealEngine/5.8.4/Engine/Source`）。

## 六、最终回复（≤ 20 行）

批次名；新写词条 id 清单；升级词条 id 清单；`--dry` 的最后一行输出；哪些词条「本项目未使用」；哪些词条的三处对照缺了哪个仓；任何没完成的项。
