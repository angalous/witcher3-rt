// Screen-space approximation. Camera parameters must match the game.
cbuffer Settings : register(b0)
{
    float Width, Height, NearZ, FarZ;
    float TanHalfFov, ReverseZ, Strength, Radius;
};
Texture2D<float4> Scene : register(t0);
Texture2D<float> Depth : register(t1);

struct Vertex
{
    float4 pos : SV_Position;
};
Vertex VSMain(uint id : SV_VertexID)
{
    Vertex v;
    float2 p = float2((id << 1) & 2, id & 2);
    v.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    return v;
}
float2 Size() { return float2(Width, Height); }
bool Valid(float2 uv) { return all(uv > 0) && all(uv < 1); }
float RawDepth(float2 uv)
{
    int2 pixel = clamp(int2(uv * Size()), int2(0, 0), int2(Size()) - 1);
    return Depth.Load(int3(pixel, 0));
}
float LinearDepth(float2 uv)
{
    float d = RawDepth(uv);
    if (ReverseZ > 0.5) d = 1 - d;
    return (NearZ * FarZ) / max(FarZ - d * (FarZ - NearZ), 0.00001);
}
float3 Position(float2 uv, float z)
{
    float aspect = Width / Height;
    return float3((uv * float2(2, -2) + float2(-1, 1)) *
        float2(TanHalfFov * aspect, TanHalfFov) * z, z);
}
float2 Project(float3 p)
{
    float2 ndc = p.xy / max(p.z, 0.00001) /
        float2(TanHalfFov * Width / Height, TanHalfFov);
    return ndc * float2(0.5, -0.5) + 0.5;
}
float Hash(float2 p)
{
    float3 q = frac(float3(p.xyx) * 0.1031);
    q += dot(q, q.yzx + 33.33);
    return frac((q.x + q.y) * q.z);
}
float3 Normal(float2 uv, float3 p)
{
    float2 px = 1 / Size();
    float2 ux = uv + float2(px.x, 0), lx = uv - float2(px.x, 0);
    float2 uy = uv + float2(0, px.y), ly = uv - float2(0, px.y);
    float3 r = Position(ux, LinearDepth(ux)) - p;
    float3 l = p - Position(lx, LinearDepth(lx));
    float3 d = Position(uy, LinearDepth(uy)) - p;
    float3 u = p - Position(ly, LinearDepth(ly));
    float3 dx = abs(r.z) < abs(l.z) ? r : l;
    float3 dy = abs(d.z) < abs(u.z) ? d : u;
    float3 n = cross(dx, dy);
    n *= rsqrt(max(dot(n, n), 1e-12));
    return dot(n, p) > 0 ? -n : n;
}
// Return a screen-space hit and distance falloff. Geometry outside the frame
// and surfaces hidden behind the visible depth layer cannot be traced.
bool Trace(float3 origin, float3 dir, float reach, float jitter,
           out float2 hitUV, out float weight)
{
    const int STEPS = 40;
    hitUV = 0;
    weight = 0;
    [loop] for (int s = 0; s < STEPS; ++s)
    {
        float t = (s + 0.5 + 0.5 * jitter) / STEPS;
        // Smaller steps near the origin improve contact detail.
        float travel = reach * t * t;
        float3 q = origin + dir * travel;
        if (q.z <= NearZ) break;
        float2 uv = Project(q);
        if (!Valid(uv)) break;
        float sceneZ = LinearDepth(uv);
        float delta = q.z - sceneZ;
        float thickness = max(reach * 0.025, sceneZ * 0.0015);
        if (delta > 0 && delta < thickness && travel > reach * 0.035)
        {
            hitUV = uv;
            weight = 1 - travel / reach;
            return true;
        }
    }
    return false;
}
float4 PSMain(Vertex v) : SV_Target
{
    float2 uv = v.pos.xy / Size();
    int2 pixel = int2(v.pos.xy);
    float4 base = Scene.Load(int3(pixel, 0));
    float raw = RawDepth(uv);
    if ((ReverseZ > 0.5 && raw < 0.00001) ||
        (ReverseZ <= 0.5 && raw > 0.99999)) return base;
    float z = LinearDepth(uv);
    float3 p = Position(uv, z);
    float3 n = Normal(uv, p);
    float3 tangent = normalize(cross(abs(n.z) < 0.9 ?
        float3(0, 0, 1) : float3(0, 1, 0), n));
    float3 bitangent = cross(n, tangent);
    float noise = Hash(pixel);
    float3 origin = p + n * max(Radius * 0.012, z * 0.0005);
    float3 bounce = 0;
    float occlusion = 0;
    const int RAYS = 48;
    [loop] for (int i = 0; i < RAYS; ++i)
    {
        float u = (i + 0.5) / RAYS;
        float phi = 6.2831853 * frac(i * 0.61803399 + noise);
        float radial = sqrt(u);
        float3 dir = tangent * (radial * cos(phi)) +
            bitangent * (radial * sin(phi)) + n * sqrt(1 - u);
        float2 hit;
        float w;
        if (Trace(origin, dir, Radius, frac(noise + i * 0.75487766), hit, w))
        {
            float3 light = Scene.Load(int3(clamp(int2(hit * Size()),
                int2(0, 0), int2(Size()) - 1), 0)).rgb;
            bounce += light * w;
            occlusion += w;
        }
    }
    bounce /= RAYS;
    occlusion /= RAYS;
    // A view-space directional light supplies an approximate soft contact shadow.
    float shadow = 0;
    float3 sun = normalize(float3(-0.4, 0.7, -0.55));
    const int SHADOW_RAYS = 8;
    [loop] for (int j = 0; j < SHADOW_RAYS; ++j)
    {
        float angle = 6.2831853 * frac(noise + j * 0.61803399);
        float spread = 0.15 * sqrt((j + 0.5) / SHADOW_RAYS);
        float3 dir = normalize(sun + float3(cos(angle), sin(angle), 0) * spread);
        float2 hit;
        float w;
        if (Trace(origin, dir, Radius * 0.5, noise, hit, w)) shadow += w;
    }
    shadow = shadow / SHADOW_RAYS * saturate(dot(n, sun));
    float3 result = base.rgb * (1 - Strength * (0.30 * occlusion + 0.35 * shadow))
        + Strength * 0.65 * bounce;
    return float4(saturate(result), base.a);
}
