// platform/hle_hud_shader.h — Clean-room HLSL shader source for rendering the
// on-GPU monitoring HUD overlay + live frame-time sparkline onto the SwapChain.
#pragma once

namespace platform {

inline constexpr const char* kHudVsHlsl = R"HLSL(
struct VSOut {
    float4 pos : SV_Position;
    float2 px  : TEXCOORD0;
};

cbuffer HudConst : register(b0) {
    float4 dims; // (rt_w, rt_h, panel_w, panel_h)
};

VSOut main(uint vid : SV_VertexID) {
    float2 uv = float2((vid == 1) ? 2.0f : 0.0f, (vid == 2) ? 2.0f : 0.0f);
    VSOut o;
    o.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    o.px = uv * dims.xy;
    return o;
}
)HLSL";

inline constexpr const char* kHudPsHlsl = R"HLSL(
ByteAddressBuffer g_hud : register(t0);

cbuffer HudConst : register(b0) {
    float4 dims; // (rt_w, rt_h, panel_w, panel_h)
};

// 5x7 bitmap glyph rows encoded as 7 rows of 5 bits: row0..3 in g.x (bits 0..19), row4..6 in g.y (bits 0..14).
uint2 GlyphBits(uint c) {
    if (c >= 97 && c <= 122) c -= 32; // a-z -> A-Z
    switch (c) {
        case 32: return uint2(0x00000u, 0x0000u); // ' '
        case 33: return uint2(0x21084u, 0x04004u); // '!'
        case 37: return uint2(0x46299u, 0x04c88u); // '%'
        case 40: return uint2(0x22224u, 0x02082u); // '('
        case 41: return uint2(0x10411u, 0x01104u); // ')'
        case 43: return uint2(0xF9080u, 0x00084u); // '+'
        case 44: return uint2(0x00000u, 0x01088u); // ','
        case 45: return uint2(0xF8000u, 0x00000u); // '-'
        case 46: return uint2(0x00000u, 0x00004u); // '.'
        case 47: return uint2(0x22108u, 0x00882u); // '/'
        case 58: return uint2(0x02080u, 0x00084u); // ':'
        case 61: return uint2(0x0F800u, 0x003e0u); // '='
        case 91: return uint2(0x21087u, 0x07042u); // '['
        case 93: return uint2(0x10417u, 0x07104u); // ']'
        case 124: return uint2(0x21084u, 0x02104u); // '|'
        case 48: return uint2(0xCEAAEu, 0x03aa9u); // '0'
        case 49: return uint2(0x21184u, 0x07108u); // '1'
        case 50: return uint2(0x7442eu, 0x07c44u); // '2'
        case 51: return uint2(0x7443eu, 0x03a08u); // '3'
        case 52: return uint2(0xF94a2u, 0x04210u); // '4'
        case 53: return uint2(0x7843fu, 0x03a08u); // '5'
        case 54: return uint2(0x7842eu, 0x03a31u); // '6'
        case 55: return uint2(0x4443fu, 0x01084u); // '7'
        case 56: return uint2(0x7462eu, 0x03a31u); // '8'
        case 57: return uint2(0xF462eu, 0x03a08u); // '9'
        case 65: return uint2(0xFC62eu, 0x04631u); // 'A'
        case 66: return uint2(0x7C62fu, 0x03e31u); // 'B'
        case 67: return uint2(0x1842eu, 0x03a21u); // 'C'
        case 68: return uint2(0x8C62fu, 0x03e31u); // 'D'
        case 69: return uint2(0x7843fu, 0x07c21u); // 'E'
        case 70: return uint2(0x7843fu, 0x00421u); // 'F'
        case 71: return uint2(0xD842eu, 0x03a31u); // 'G'
        case 72: return uint2(0xFC631u, 0x04631u); // 'H'
        case 73: return uint2(0x2108eu, 0x03884u); // 'I'
        case 74: return uint2(0x4211cu, 0x01929u); // 'J'
        case 75: return uint2(0x394b1u, 0x0464au); // 'K'
        case 76: return uint2(0x10421u, 0x07c21u); // 'L'
        case 77: return uint2(0xAD6b1u, 0x04631u); // 'M'
        case 78: return uint2(0xAD671u, 0x04673u); // 'N'
        case 79: return uint2(0x8C62eu, 0x03a31u); // 'O'
        case 80: return uint2(0x7C62fu, 0x00421u); // 'P'
        case 81: return uint2(0x8C62eu, 0x05935u); // 'Q'
        case 82: return uint2(0x7C62fu, 0x0454au); // 'R'
        case 83: return uint2(0x7043eu, 0x03a08u); // 'S'
        case 84: return uint2(0x2109fu, 0x01084u); // 'T'
        case 85: return uint2(0x8C631u, 0x03a31u); // 'U'
        case 86: return uint2(0x8C631u, 0x0114au); // 'V'
        case 87: return uint2(0xAD631u, 0x02ab5u); // 'W'
        case 88: return uint2(0x22a31u, 0x0464au); // 'X'
        case 89: return uint2(0x22a31u, 0x01084u); // 'Y'
        case 90: return uint2(0x2223fu, 0x07c44u); // 'Z'
        default: return uint2(0x00000u, 0x00000u);
    }
}

bool SampleGlyph(uint ch, int gx, int gy) {
    if (gx < 0 || gx >= 5 || gy < 0 || gy >= 7) return false;
    uint2 b = GlyphBits(ch);
    uint bit = (gy < 4) ? ((b.x >> (gy * 5 + gx)) & 1u)
                        : ((b.y >> ((gy - 4) * 5 + gx)) & 1u);
    return bit != 0u;
}

float4 main(float4 pos : SV_Position, float2 px : TEXCOORD0) : SV_Target0 {
    float margin = 20.0f;
    float pw = dims.z;
    float ph = dims.w;
    if (px.x < margin || px.x >= margin + pw || px.y < margin || px.y >= margin + ph) {
        discard;
    }

    float2 lp = px - float2(margin, margin);
    // Crisp border + dark glass backdrop
    if (lp.x < 2.0f || lp.y < 2.0f || lp.x >= pw - 2.0f || lp.y >= ph - 2.0f) {
        return float4(0.18f, 0.72f, 0.96f, 0.85f);
    }

    float4 col = float4(0.035f, 0.055f, 0.095f, 0.84f);

    uint num_lines = g_hud.Load(0);
    uint cols = g_hud.Load(4);
    uint hist_count = g_hud.Load(8);
    float hist_max = max(asfloat(g_hud.Load(12)), 1.0f);

    // Bitmap text zone: 2x scale -> cell 12x18 px (char 10x14 + gap)
    float tx = lp.x - 16.0f;
    float ty = lp.y - 14.0f;
    if (tx >= 0.0f && ty >= 0.0f) {
        uint row = (uint)(ty / 20.0f);
        uint col_idx = (uint)(tx / 12.0f);
        if (row < num_lines && col_idx < cols) {
            int gx = (int)(((uint)tx % 12u) / 2u);
            int gy = (int)(((uint)ty % 20u) / 2u);
            uint linelen_words = (cols + 3u) / 4u;
            uint byte_idx = (row * linelen_words * 4u) + col_idx;
            uint packed = g_hud.Load((4u + (byte_idx >> 2)) * 4u);
            uint ch = (packed >> ((byte_idx & 3u) * 8u)) & 0xFFu;
            if (SampleGlyph(ch, gx, gy)) {
                if (row == 0u) return float4(0.32f, 0.90f, 1.00f, 1.0f); // header cyan
                if (row == 1u) return float4(0.45f, 1.00f, 0.62f, 1.0f); // fps green
                return float4(0.92f, 0.95f, 0.98f, 1.0f);
            }
        }
    }

    // Bottom sparkline frame-time bar chart
    float gy0 = ph - 78.0f;
    float gy1 = ph - 14.0f;
    float gx0 = 16.0f;
    float gx1 = pw - 16.0f;
    if (lp.x >= gx0 && lp.x < gx1 && lp.y >= gy0 && lp.y < gy1 && hist_count > 0u) {
        col = float4(0.02f, 0.03f, 0.06f, 0.92f);
        float frac_x = (lp.x - gx0) / max(gx1 - gx0, 1.0f);
        uint idx = min((uint)(frac_x * (float)hist_count), hist_count - 1u);
        float ms = asfloat(g_hud.Load((180u + idx) * 4u));
        float norm_h = saturate(ms / hist_max);
        float bar_y = gy1 - norm_h * (gy1 - gy0 - 4.0f);
        if (lp.y >= bar_y) {
            float3 bar_c = lerp(float3(0.15f, 0.92f, 0.55f), float3(1.0f, 0.35f, 0.25f), saturate(norm_h));
            return float4(bar_c, 0.95f);
        }
    }

    return col;
}
)HLSL";

} // namespace platform
