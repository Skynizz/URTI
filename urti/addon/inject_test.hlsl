// URTI injection test: a full-screen pass drawn into the game's colour just before its temporal upscaler (urti.ini
// inject_test=1). Multiplicative blend (destination times source): the left half of the scene turns slightly red. Seen
// in game after DLSS, under the user interface, it proves the place: the light URTI adds there goes through the game's
// upscaler, tonemapping and user interface like its own.

cbuffer Constants : register(b0)
{
    float width;  // the colour's width in pixels
    float height;
    float strength; // 0: nothing, 1: full tint
    float pad;
};

void vs(uint id : SV_VertexID, out float4 position : SV_Position)
{
    const float2 uv = float2((id << 1) & 2, id & 2);
    position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 ps(float4 position : SV_Position) : SV_Target
{
    if (position.x > width * 0.5)
        discard;
    return float4(1.0, 1.0 - 0.4 * strength, 1.0 - 0.4 * strength, 1.0);
}
