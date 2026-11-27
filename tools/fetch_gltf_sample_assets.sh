#!/usr/bin/env bash
# M-REF0: 从 KhronosGroup/glTF-Sample-Assets 拉取「正确性测试」模型子集。
# 只收 CC0 / CC-BY 许可；README 命中 NonCommercial 一律跳过（选型硬闸）。
# 模型/截图路径不硬编码：从各模型 README 的
#   [Download GLB](https://.../Models/<M>/glTF-Binary/<M>.glb)
#   ![screenshot](screenshot/screenshot.png)
# 两行解析真实相对路径（不同模型目录结构不同）。
# 经 gh-proxy 镜像访问 raw.githubusercontent.com（本机直连 github 不可用）。
# 用法: bash tools/fetch_gltf_sample_assets.sh [ModelName ...]
#       不带参数 = 拉默认清单；带参数 = 只拉指定模型（补漏用）。
set -u
BASE="https://gh-proxy.com/https://raw.githubusercontent.com/KhronosGroup/glTF-Sample-Assets/main"
DEST="assets/thirdparty/gltf-sample-assets/Models"
LOG="bg-ref-dl.log"

DEFAULT_MODELS=(
  MetalRoughSpheres          # 金属度/粗糙度网格（CC-BY, Analytical Graphics）
  ToyCar                     # clearcoat/sheen/transmission（CC0）
  ClearCoatCarPaint          # 清漆车漆（CC0, Eric Chadwick）
  IridescenceSuzanne         # 薄膜虹彩（CC0）
  NormalTangentTest          # 法线/切线正确性（CC0, Microsoft）
  NormalTangentMirrorTest    # 法线/切线镜像（CC0, Microsoft）
  AlphaBlendModeTest         # ALPHA/BLEND/MASK 模式（CC0）
  MultiUVTest                # 多 UV set（CC0）
  SpecularTest               # KHR_materials_specular（CC-BY, Google）
  EnvironmentTest            # IBL 环境一致性（CC0, Google）
  TransmissionRoughnessTest  # 透射+粗糙度（CC0）
  AttenuationTest            # 体积衰减（CC0）
  GlamVelvetSofa             # sheen 光泽（CC-BY, Wayfair）
  AnisotropyBarnLamp         # 各向异性（CC-BY, Wayfair）
)
MODELS=("${@:-${DEFAULT_MODELS[@]}}")

echo "[$(date +%F\ %T)] start, ${#MODELS[@]} models" | tee -a "$LOG"
ok=0; fail=0
for M in "${MODELS[@]}"; do
  d="$DEST/$M"
  mkdir -p "$d/screenshot" "$d/glTF-Binary"
  readme="$d/README.md"
  if ! curl -sf --retry 3 --max-time 60 "$BASE/Models/$M/README.md" -o "$readme"; then
    echo "[$M] FAIL README (404?)" | tee -a "$LOG"; fail=$((fail+1)); continue
  fi
  if grep -qiE "NonCommercial|CC-BY-NC" "$readme"; then
    echo "[$M] SKIP (NC license)" | tee -a "$LOG"; fail=$((fail+1)); continue
  fi
  lic=$(grep -A3 "^## Legal" "$readme" | tr '\n' ' ' | cut -c1-160)

  # 1) 模型文件：优先解析 README 的 Download GLB 直链，退化试 glTF-Binary/<M>.glb
  glb_rel=$(grep -oE 'Models/'"$M"'/[A-Za-z0-9_/-]+\.glb' "$readme" | head -1)
  got_glb=0
  for rel in "$glb_rel" "Models/$M/glTF-Binary/$M.glb"; do
    [ -n "$rel" ] || continue
    if curl -sf --retry 3 --max-time 300 "$BASE/$rel" -o "$d/$(basename "$rel")"; then
      got_glb=1; break
    fi
  done
  if [ "$got_glb" != 1 ]; then
    # 多文件 glTF（glTF/ 目录）：只拉 .gltf 主文件留档，bin/贴图标记缺
    if curl -sf --retry 3 --max-time 60 "$BASE/Models/$M/glTF/$M.gltf" -o "$d/glTF/$M.gltf" 2>/dev/null; then
      echo "[$M] PARTIAL (multi-file glTF, bin/textures not fetched)" | tee -a "$LOG"; ok=$((ok+1)); continue
    fi
    echo "[$M] FAIL model file" | tee -a "$LOG"; fail=$((fail+1)); continue
  fi

  # 2) 参考截图：解析 README 的 ![screenshot](...) 相对路径
  shot_rel=$(grep -oE '\!\[screenshot\]\([^)]+\)' "$readme" | sed 's/.*(\(.*\))/\1/' | head -1)
  if [ -n "$shot_rel" ] && curl -sf --retry 3 --max-time 120 "$BASE/Models/$M/$shot_rel" -o "$d/screenshot/screenshot.png"; then
    :
  else
    echo "[$M] WARN no screenshot" | tee -a "$LOG"
  fi
  echo "[$M] OK ($lic)" | tee -a "$LOG"; ok=$((ok+1))
done
echo "[$(date +%F\ %T)] done: ok=$ok fail=$fail" | tee -a "$LOG"
