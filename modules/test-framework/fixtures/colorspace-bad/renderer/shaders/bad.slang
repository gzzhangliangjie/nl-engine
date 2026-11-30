// CS0 negative fixture: intentional colorspace violations.
// Not under renderer/shaders, so the default repo-wide scan never sees it.
float3 srgbToLinear(float3 c) { return pow(c, float3(2.2)); }
float3 srgbToLinear(float3 c) { return pow(c, float3(2.2)); }

float3 badCurve(float3 c)
{
    return pow(c, 1.0f / 2.2f) * 2.2f;
}

float3 badConstants()
{
    return float3(0.04045f, 12.92f, 0.4545f);
}
