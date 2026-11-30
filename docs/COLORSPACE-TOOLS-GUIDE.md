# COLORSPACE-TOOLS-GUIDE — 色彩空间护栏工具（M-CS0）

> 2026-11-30 落地。工具版本无 GPU 截图，交代物 = 展示台工具卡 `cs-lint` + 证据图
> `example/cs-lint/colorspace-lint.png`（由 `--json` 真实输出生成，非手绘）。
> 计划归属：`docs/COLORSPACE-PLAN.md` M-CS0（报告模式；M-CS1 切强制）。

## 1. 入口

```bash
# 仓库根
python modules/test-framework/check-colorspace.py            # 报告模式，退出 0
python modules/test-framework/check-colorspace.py --json     # 机器输出
python modules/test-framework/check-colorspace.py --strict   # 有违规退出 1
python modules/test-framework/check-colorspace.py --selftest # 内置样例自测
# 薄包装（展示台/回归用）
tools/check-colorspace.bat --help
```

退出码：`0` 报告完成 / 干净或自测通过；`1` `--strict` 下发现违规；`2` 用法错误（扫描根无 `renderer/shaders`）。

## 2. 规则

| 规则 | 内容 | 现状 |
|---|---|---|
| **CS1** 手写曲线 | `pow(..., 2.2)`、`pow(..., 1/2.2)`、`* 2.2f`、`0.4545`、`12.92f`、`0.04045f`（排除精确转换函数定义体） | **25 处 / 11 文件** |
| **CS2** 绕过命名入口 | scene color 的 `sceneColorLoad/Store` 入口对未落地（M-CS1），当前显式 `SKIPPED` | 0（未启用） |
| **CS3** 重复定义 | `srgbToLinear` / `linearToSrgb` / `gamma22Encode` / `gamma22Decode` 同名同签名出现 >1 次 | **3 份**（direct/material/model 各一份） |

存量分布（2026-11-30 证据图）：`model.slang` 8、`direct.slang` 6、`material.slang` 4、
`probe_gather.slang` 2、`restir.slang` 2，其余 6 个文件各 1。

> M-CS1 目标：全部收进 `renderer/shaders/colorspace.slangh` 单源（`srgbToLinear` /
  `linearToSrgb` / `gamma22Encode/Decode` / `legacyBrighten22`），运算体逐字符不变，
> lint 转 `--strict` 接入回归 preflight / pre-commit。M-CS2（类型化）随 M-RF3。

## 3. 展示台工具卡（`cs-lint`）

| 用例 | args | expectExit | expectLog |
|---|---|---|---|
| `usage` | `--help` | 0 | `usage:` |
| `report` | `--json` | 0 | `"counts"` |
| `strict-negative` | `--root {root}/modules/test-framework/fixtures/colorspace-bad --strict` | 1 | `CS1 hits` |

负向 fixture 入库在 `modules/test-framework/fixtures/colorspace-bad/`（不在
`renderer/shaders` 下，默认扫描不会误吃）；它含两份 `srgbToLinear` 定义 + 手写
`1/2.2` + 常数三连，用于证明 strict 一直在线（未来存量清零后仍然有效）。

实跑（2026-11-30）：

```
$ python modules/test-framework/check-colorspace.py --selftest
SELFTEST PASS (clean CS1=0; dirty CS1=2 CS3=2)

$ python modules/test-framework/check-colorspace.py --json | jq .counts
{"CS1": 25, "CS2": 0, "CS3": 3}

$ python modules/test-framework/check-colorspace.py --root modules/test-framework/fixtures/colorspace-bad --strict
colorspace lint (report mode) ...
  CS1 hand-written curve : 2
  CS3 duplicate function : 2
CS1 hits:
  renderer/shaders/bad.slang:8  [pow(...,2.2)]  return pow(c, 1.0f / 2.2f) * 2.2f;
...
(exit 1)
```

## 4. 证据图

`example/cs-lint/colorspace-lint.png`（1120×614）：

```bash
python tools/colorspace_preview.py --out example/cs-lint/colorspace-lint.png
```

图由 `check-colorspace.py --json` 的真实计数与文件名生成：按文件水平条形图，
橙 = CS1 手写曲线、蓝 = CS3 重复定义，底注「M-CS1 目标：全部收进 colorspace.slangh
单源，存量归零」。**禁止手绘示意**（工具版本交代物铁律）。

## 5. 与其它闸的关系

- `--strict` 尚未接入回归 / pre-commit（M-CS0 只报告）；接入时机 = M-CS1 存量归零后。
- `expectPixel`（绝对像素断言）是 M-CS0 计划内的另一半，随 M-CS1 的标定卡 K1 一起落
  （回归框架 `regression.py` / `showcase/server.py` 同一套语义）。
- 案发登记：`docs/流程禁手台账.md`「色彩域转换」族（2026-11-30 补三案）。
