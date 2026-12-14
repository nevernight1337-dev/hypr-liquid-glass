#pragma once

// Шейдеры жидкого стекла под окнами.
//
// Фрагментный шейдер — перенос части FRAGMENT из engine.ts проекта liquid-glass
// (через Qt-порт ~/.config/quickshell/glass/shaders/glass.frag):
//   MIT © 2026 Bilal Abdullah Gürşen — https://github.com/bilalgursen/liquid-glass
//   полный текст лицензии: LICENSE-liquid-glass в корне этого репозитория.
// Формулы и константы оставлены как в оригинале: на них держится вид.
//
// Отличия от оригинала:
//   • работает в пикселях кадра Hyprland: форма окна приходит как box/radius/roundPower,
//     а не как «дизайн-единицы» и uCenter/uHalf;
//   • фон берётся из двух текстур: tex — уже размытый Hyprland'ом, sharpTex — без размытия;
//     вместо mip-уровней uBack и пары uBlurCenter/uBlurEdge их смесь clarity/edgeClarity;
//   • оставлены только преломление (линза у края, увеличение, дисперсия), блик сверху,
//     внутренняя тень, светлый кант с френелем и каустика. Капли, слияние, отражение
//     окружения (uAround), свечение, тень снаружи и рамки убраны;
//   • «студийный» свет справа растянут по высоте окна (в оригинале он рассчитан на
//     пилюли высотой ~60 px);
//   • суммарный сдвиг выборки ограничен maxShift: за пределами повреждённой области
//     размытый кадр не определён.

namespace LiquidGlass::Shaders {

    inline constexpr const char* VERTEX = R"#(#version 300 es
precision highp float;
void main() {
    // Полноэкранный прямоугольник без буферов: 4 вершины для TRIANGLE_STRIP.
    vec2 p = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1)) * 2.0 - 1.0;
    gl_Position = vec4(p, 0.0, 1.0);
}
)#";

    inline constexpr const char* FRAGMENT = R"#(#version 300 es
precision highp float;

uniform sampler2D tex;       // фон, размытый Hyprland
uniform sampler2D sharpTex;  // тот же фон без размытия

uniform vec2  fbSize;        // размер кадра, px
uniform vec4  box;           // окно в пикселях кадра: x, y, w, h
uniform float scale;         // масштаб монитора: параметры ниже — в логических px
uniform float radius;        // скругление окна, px кадра
uniform float roundPower;    // степень скругления (2 — окружность)
uniform float flipY;         // 1, если ось y кадра смотрит вверх

uniform float refraction;      // сила преломления у края, логические px
uniform float bevel;         // ширина фаски-линзы, логические px
uniform float edgeBand;      // доля фаски, где фон загибается
uniform float bendCurve;     // крутизна загиба
uniform float mag;           // увеличение в середине
uniform float disp;          // дисперсия (расщепление цветов)
uniform float maxShift;      // предел сдвига выборки, логические px
uniform float clarity;       // середина: 0 — фон размыт, 1 — прозрачное стекло
uniform float edgeClarity;   // то же на фаске: там видно, как фон загибается

uniform float rim;           // светлый кант по контуру
uniform float rimWidth;
uniform float fresnelK;
uniform float inner;         // внутренняя тень у края
uniform float topRefl;       // блик сверху
uniform float topBase;
uniform float caustic;       // тёплая каустика у нижнего края
uniform float saturation;
uniform vec2  lightDir;      // направление света (y вниз)
uniform float lightMix;      // 0 — «студийный» свет, 1 — по lightDir

out vec4 fragColor;

vec2  gHalf;
float gRadius;
float gPower;

float powLength(vec2 v, float p) {
    v = abs(v);
    if (abs(p - 2.0) < 0.001) return length(v);
    return pow(pow(v.x, p) + pow(v.y, p), 1.0 / p);
}
// Скруглённый прямоугольник со степенью скругления как у Hyprland.
float shape(vec2 p) {
    vec2 q = abs(p) - gHalf + gRadius;
    vec2 o = max(q, 0.0);
    float corner = (o.x > 0.0 || o.y > 0.0) ? powLength(o, gPower) : 0.0;
    return corner + min(max(q.x, q.y), 0.0) - gRadius;
}
float dim(float k) { return pow(clamp(k, 0.0, 1.0), 1.0 / 2.2); }
vec3  dim(vec3 k)  { return pow(clamp(k, 0.0, 1.0), vec3(1.0 / 2.2)); }
float height(vec2 p, float bev) {
    float t = pow(clamp(-shape(p) / bev, 0.0, 1.0), 1.0 / 1.4);
    return sqrt(1.0 - (1.0 - t) * (1.0 - t));
}

vec2 gCenterPx;
vec2 gMinUv;
vec2 gMaxUv;
float gYSign;

// Точка окна в логических px от центра (y вниз) -> uv кадра.
vec2 toUv(vec2 local) {
    vec2 px = gCenterPx + vec2(local.x, local.y * gYSign) * scale;
    return clamp(px / fbSize, gMinUv, gMaxUv);
}
vec2 limit(vec2 local, vec2 at) {
    vec2 d = at - local;
    float l = length(d);
    return l > maxShift ? local + d * (maxShift / l) : at;
}
float gClear;
vec3 backdrop(vec2 uv) {
    vec3 b = texture(tex, uv).rgb;
    if (gClear > 0.0) b = mix(b, texture(sharpTex, uv).rgb, gClear);
    return b;
}

void main() {
    vec2 frag = gl_FragCoord.xy;
    vec4 base = texture(tex, frag / fbSize);

    vec2 halfPx = box.zw * 0.5;
    gCenterPx = box.xy + halfPx;
    gYSign = flipY > 0.5 ? -1.0 : 1.0;
    vec2 local = (frag - gCenterPx) / scale;
    local.y *= gYSign;

    gHalf   = max(halfPx / scale, vec2(1.0));
    gRadius = clamp(radius / scale, 0.0, min(gHalf.x, gHalf.y));
    gPower  = clamp(roundPower, 1.0, 10.0);

    float dist = shape(local);
    float aa = max(fwidth(dist), 1e-4);
    float mask = 1.0 - smoothstep(-aa, aa, dist);
    if (mask <= 0.0) {
        fragColor = base;
        return;
    }

    // Выборки не выходят за окно: там размытый кадр может быть не посчитан.
    vec2 halfTexel = 0.5 / fbSize;
    vec2 lo = box.xy / fbSize, hi = (box.xy + box.zw) / fbSize;
    gMinUv = clamp(min(lo, hi) + halfTexel, vec2(0.0), vec2(1.0));
    gMaxUv = clamp(max(lo, hi) - halfTexel, vec2(0.0), vec2(1.0));

    float bev = max(min(bevel, min(gHalf.x, gHalf.y)), 1.0);
    float ny = local.y / gHalf.y;
    float nx = local.x / gHalf.x;
    float ly = local.y;

    // Нормаль поверхности из поля высоты фаски.
    float e = 1.25;
    float h = height(local, bev);
    vec2 grad = vec2(height(local + vec2(e, 0.0), bev) - h, height(local + vec2(0.0, e), bev) - h) / e;
    vec3 normal = normalize(vec3(-grad * 42.0, 1.0));
    float depth = clamp(1.0 - h, 0.0, 1.0);
    float edge = 1.0 - smoothstep(0.0, bev * edgeBand, -dist);
    vec2 dir = normalize(vec2(shape(local + vec2(e, 0.0)) - dist, shape(local + vec2(0.0, e)) - dist) + 1e-6);

    // Как uBlurCenter/uBlurEdge в оригинале: на фаске фон чётче, чем в середине.
    gClear = mix(clarity, edgeClarity, pow(1.0 - smoothstep(0.0, bev, -dist), 1.3));

    // Преломление: увеличить середину, загнуть фон внутрь у края, слегка расщепить цвета.
    vec2 magnified = local / (mag * h + 1.0);
    vec2 bend = -dir * refraction * pow(edge, bendCurve);
    float split = disp * 0.35;
    vec3 glass = vec3(
        backdrop(toUv(limit(local, magnified + bend * (1.0 + split)))).r,
        backdrop(toUv(limit(local, magnified + bend))).g,
        backdrop(toUv(limit(local, magnified + bend * (1.0 - split)))).b);
    if (saturation != 1.0) glass = max(mix(vec3(dot(glass, vec3(0.2126, 0.7152, 0.0722))), glass, saturation), 0.0);

    // Блик сверху.
    float top = (1.0 - smoothstep(-0.05, 0.75, ny)) * (1.0 - nx * 0.12) * topRefl * 0.6 + topBase;
    glass *= dim(1.0 - vec3(1.0, 1.0, 0.72) * top);

    // Внутренняя тень у края.
    float up = clamp(-dir.y, 0.0, 1.0);
    float right = clamp(dir.x, 0.0, 1.0);
    float left = clamp(-dir.x, 0.0, 1.0);
    float down = clamp(dir.y, 0.0, 1.0);
    float inn = inner;
    float innerBand = smoothstep(bev * -0.19, bev * -0.024, dist);
    glass *= dim(1.0 - innerBand * (up + left * 0.6 + right * 0.3 + down * 0.15) * inn * 2.2);
    float deepBand = smoothstep(bev * -0.73, bev * -0.13, dist);
    glass *= dim(1.0 - deepBand * left * inn * 2.0);
    float hx = (dist + bev * 0.45) / (bev * 0.26);
    float ring = exp(-hx * hx);
    glass *= dim(1.0 - ring * (right * 0.9 + up * 0.5 + left * 0.4 + down * 0.3) * inn * 1.5);

    // Светлый кант и френель.
    float fresnel = pow(clamp(1.0 - normal.z, 0.0, 1.0), 6.0);
    float rimW = max(1.1 / scale, 1.0) * rimWidth;
    float rimLine = 1.0 - smoothstep(0.0, rimW * 1.6, abs(dist + rimW * 1.8));
    float reach = max(30.0, gHalf.y * 0.75);
    float fall = exp(-(ly / reach) * (ly / reach));
    float studio = right * right * fall * 0.9 + down * down * 0.2 + left * left * 0.55;
    float lightCos = dot(dir, normalize(lightDir + 1e-6));
    float facing = clamp(lightCos, 0.0, 1.0);
    float away = clamp(-lightCos, 0.0, 1.0);
    float aimed = facing * facing * 0.9 + away * away * 0.55;
    float lean = lightMix * 0.4;
    float rimDir = mix(studio, aimed, lean);
    float front = mix(right, facing, lean);
    glass += vec3(1.0) * (rimLine * rimDir * rim + fresnel * front * fresnelK * step(0.001, rim));

    // Каустика: тёплый свет, собранный у нижнего края.
    glass += vec3(1.0, 0.92, 0.86) * smoothstep(0.72, 0.98, depth) * down * caustic;

    fragColor = mix(base, vec4(clamp(glass, 0.0, 1.0) * base.a, base.a), mask);
}
)#";

    // Стекло под слоем оболочки: форма — альфа самого слоя (его текстуры), а вид — тот же,
    // что у оболочки и на liquidglass.onemorethink.dev: перенос edge-режима FRAGMENT из
    // engine.ts liquid-glass (MIT © 2026 Bilal Abdullah Gürşen, LICENSE-liquid-glass).
    // Формулы и константы — как в оригинале, в его «дизайн-единицах»: единица = высота
    // элемента / 120 (как unit в GlassSurface.qml), так что фаска и загиб растут с элементом.
    //
    // Оригинал знает форму аналитически (shape(), uCenter, uHalf). Здесь её нет, поэтому
    // сначала два прохода в буферы в ds раз меньше слоя:
    //  1. LAYER_SDF_FRAGMENT: расстояние до края маски со знаком (минус — внутри), лучами
    //     по 24 направлениям с уточнением делением пополам; до rcap px.
    //  2. LAYER_GEOM_FRAGMENT: где середина элемента и каков он: от точки до края лучами
    //     вверх, вниз, влево, вправо (шаги по полю расстояний) и вглубь до «хребта».
    //     Отсюда половины размера (uHalf) и смещение от середины (local).
    //  3. LAYER_FRAGMENT: стекло по формулам оригинала: высота фаски и нормаль из поля
    //     расстояний, загиб внутрь у края, дисперсия, лёгкое размытие к краю (вместо
    //     mip-уровней — выборки по спирали из резкого кадра), блик сверху, внутренняя
    //     тень, кант со «студийным» светом и френелем, каустика.
    // Не перенесены: отражение соседей (uAround), тень снаружи, свечение, слияние, капли,
    // тонировка и рамки — их рисует оболочка.
    // Вне маски отдаётся фон без изменений, поэтому layer rule ignore_alpha не нужен,
    // а край сглажен: на краевых пикселях фон и стекло смешиваются по альфе.
#define LG_LAYER_MASK R"#(
uniform sampler2D maskTex;   // текстура слоя: берётся только альфа
uniform vec4  box;           // слой в пикселях кадра: x, y, w, h
uniform vec4  uvRect;        // часть текстуры слоя, что видна в box: x0, y0, x1, y1
uniform float opaqueMask;    // 1 — у текстуры нет альфы: стекло во весь box
uniform float thr;           // порог альфы: выше — стекло

float maskAt(vec2 px) {
    vec2 q = (px - box.xy) / box.zw;
    if (q.x < 0.0 || q.y < 0.0 || q.x > 1.0 || q.y > 1.0) return 0.0;
    if (opaqueMask > 0.5) return 1.0;
    float a = texture(maskTex, mix(uvRect.xy, uvRect.zw, q)).a;
    return smoothstep(thr, thr + max(thr, 0.02), a);
}
)#"

// Чтение маленьких буферов поля: px кадра -> uv; за пределами слоя — «снаружи».
#define LG_LAYER_FIELD R"#(
uniform vec2  fieldSpan;     // сколько px кадра покрывает буфер поля
uniform vec2  fieldTexel;    // 1 / размер буфера поля
uniform vec2  fieldMax;      // uv последнего записанного тексела (его центр)

vec2 fieldUv(vec2 px) { return clamp((px - box.xy) / fieldSpan, 0.5 * fieldTexel, fieldMax); }
bool inBox(vec2 px) { vec2 q = px - box.xy; return q.x >= 0.0 && q.y >= 0.0 && q.x <= box.z && q.y <= box.w; }
)#"

    inline constexpr const char* LAYER_SDF_FRAGMENT = "#version 300 es\nprecision highp float;\n" LG_LAYER_MASK R"#(
uniform float ds;            // во сколько раз буфер меньше слоя
uniform float rcap;          // дальше внутри не ищем, px кадра
out vec4 fragColor;

bool inside(vec2 q) { return maskAt(q) >= 0.5; }

const int DIRS = 24;
const int STEPS = 12;

void main() {
    // Центр тексела i + 0.5 — точка box.xy + (i + 0.5)·ds.
    vec2 p = box.xy + gl_FragCoord.xy * ds;
    bool in0 = inside(p);
    // Снаружи нужно только ближнее к краю: для градиента у края.
    float cap = in0 ? rcap : 3.0 * ds + 2.0;
    float best = cap;
    float stp = cap / float(STEPS);
    for (int k = 0; k < DIRS; ++k) {
        float an = (float(k) + 0.5) * 6.28318531 / float(DIRS);
        vec2 d = vec2(cos(an), sin(an));
        float lo = 0.0;
        for (int i = 1; i <= STEPS; ++i) {
            float r = stp * float(i);
            if (lo >= best) break;
            if (inside(p + d * r) != in0) {
                float a = lo, b = r;
                for (int j = 0; j < 9; ++j) {
                    float c = 0.5 * (a + b);
                    if (inside(p + d * c) != in0) b = c; else a = c;
                }
                best = min(best, 0.5 * (a + b));
                break;
            }
            lo = r;
        }
    }
    fragColor = vec4(in0 ? -best : best, 0.0, 0.0, 1.0);
}
)#";

    inline constexpr const char* LAYER_GEOM_FRAGMENT = "#version 300 es\nprecision highp float;\n" LG_LAYER_MASK LG_LAYER_FIELD R"#(
uniform sampler2D sdfTex;
uniform float ds;
uniform float rcap;
out vec4 fragColor;

float sdfAt(vec2 px) { return inBox(px) ? texture(sdfTex, fieldUv(px)).r : ds; }

// От точки внутри до края по лучу d: шаги по полю расстояний (каждый не дальше края).
float reach(vec2 p, vec2 d) {
    float t = 0.0;
    for (int i = 0; i < 48; ++i) {
        float s = -sdfAt(p + d * t);
        if (s <= 0.35) return t + max(s, 0.0);
        t += max(s, 0.75);
    }
    return t;
}

void main() {
    vec2 p = box.xy + gl_FragCoord.xy * ds;
    float d0 = sdfAt(p);
    vec2 g = vec2(sdfAt(p + vec2(ds, 0.0)) - sdfAt(p - vec2(ds, 0.0)), sdfAt(p + vec2(0.0, ds)) - sdfAt(p - vec2(0.0, ds)));
    vec2 out_ = length(g) > 1e-5 ? normalize(g) : vec2(0.0, -1.0); // наружу
    if (d0 > 3.0 * ds + 1.0) {
        fragColor = vec4(0.0);
        return;
    }
    // У края и снаружи считаем от ближней точки внутри, затем сдвигаем обратно.
    vec2 q = d0 > -1.5 ? p - out_ * (d0 + 1.5) : p;

    float up = reach(q, vec2(0.0, -1.0)), down = reach(q, vec2(0.0, 1.0));
    float left = reach(q, vec2(-1.0, 0.0)), right = reach(q, vec2(1.0, 0.0));

    // Глубина «хребта» по лучу внутрь: у капсулы это половина высоты и на её закруглениях.
    float best = -sdfAt(q);
    float t = 0.0;
    for (int i = 0; i < 24; ++i) {
        t += max(ds, best * 0.2);
        float v = -sdfAt(q - out_ * t);
        if (v < best - ds) break;
        best = max(best, v);
    }

    float halfY = max(best, 0.5 * (up + down));
    float halfX = max(best, 0.5 * (left + right));
    float ly = 0.5 * (up - down) + (p.y - q.y);
    float lx = 0.5 * (left - right) + (p.x - q.x);
    fragColor = vec4(halfY, ly, halfX, lx);
}
)#";

    inline constexpr const char* LAYER_FRAGMENT = "#version 300 es\nprecision highp float;\n" LG_LAYER_MASK LG_LAYER_FIELD R"#(
uniform sampler2D tex;       // кадр под слоем, без размытия
uniform sampler2D sdfTex;    // проход 1
uniform sampler2D geomTex;   // проход 2

uniform vec2  fbSize;        // размер кадра, px
uniform float scale;         // масштаб монитора
uniform float designHeight;  // высота элемента для единиц, px кадра; 0 — своя у каждого

// Дизайн-единицы оригинала (высота элемента = 120).
uniform float refraction;
uniform float bevel;
uniform float bevelMax;      // предел фаски, px кадра
uniform float edgeBand;
uniform float bendCurve;
uniform float mag;
uniform float disp;
uniform float blurCenter;    // уровни размытия, как uBlurCenter / uBlurEdge (mip-уровни)
uniform float blurEdge;
uniform float frost;         // матовость, сигма в px кадра
uniform float reachPx;       // предел сдвига выборки, px кадра
uniform float rim;
uniform float rimWidth;
uniform float fresnelK;
uniform float inner;
uniform float topRefl;
uniform float topBase;
uniform float caustic;
uniform float saturation;
uniform vec2  lightDir;
uniform float lightMix;

out vec4 fragColor;

// Поле — кубическим B-сплайном (четыре билинейные выборки): у билинейного производная
// скачет на каждом текселе, и сильный загиб превращает эти изломы в ступеньки.
float sdfAt(vec2 px) {
    if (!inBox(px)) return 1.0;
    vec2 tc = fieldUv(px) / fieldTexel - 0.5;
    vec2 f = fract(tc);
    tc -= f;
    vec2 f2 = f * f, f3 = f2 * f;
    vec2 w0 = (1.0 - 3.0 * f + 3.0 * f2 - f3) / 6.0;
    vec2 w1 = (4.0 - 6.0 * f2 + 3.0 * f3) / 6.0;
    vec2 w2 = (1.0 + 3.0 * f + 3.0 * f2 - 3.0 * f3) / 6.0;
    vec2 w3 = f3 / 6.0;
    vec2 s0 = w0 + w1, s1 = w2 + w3;
    vec2 c0 = (tc - 0.5 + w1 / s0) * fieldTexel;
    vec2 c1 = (tc + 1.5 + w3 / s1) * fieldTexel;
    vec2 lo = 0.5 * fieldTexel;
    c0 = clamp(c0, lo, fieldMax);
    c1 = clamp(c1, lo, fieldMax);
    float a = texture(sdfTex, vec2(c0.x, c0.y)).r, b = texture(sdfTex, vec2(c1.x, c0.y)).r;
    float c = texture(sdfTex, vec2(c0.x, c1.y)).r, d = texture(sdfTex, vec2(c1.x, c1.y)).r;
    vec2 sx = s0 / (s0 + s1);
    return mix(mix(d, c, sx.x), mix(b, a, sx.x), sx.y);
}

float dim(float k) { return pow(clamp(k, 0.0, 1.0), 1.0 / 2.2); }
vec3  dim(vec3 k)  { return pow(clamp(k, 0.0, 1.0), vec3(1.0 / 2.2)); }
float gBevel;
float height(float d) {
    float t = pow(clamp(-d / gBevel, 0.0, 1.0), 1.0 / 1.4);
    return sqrt(1.0 - (1.0 - t) * (1.0 - t));
}

// Фон в точке px кадра. lod — как mip-уровень оригинала: окно примерно 2^lod px; вместо
// mip-цепочки — 12 выборок по спирали с гауссовыми весами.
vec3 backdrop(vec2 px, float lod) {
    vec2 lo = 0.5 / fbSize, hi = 1.0 - lo;
    float s = 0.45 * exp2(lod);
    float sigma = sqrt(s * s + frost * frost);
    if (sigma < 0.6) return texture(tex, clamp(px / fbSize, lo, hi)).rgb;
    vec3 sum = vec3(0.0);
    float total = 0.0;
    for (int i = 0; i < 12; ++i) {
        float f = float(i) + 0.5;
        float r = sqrt(f / 12.0) * 2.2 * sigma;
        float a = f * 2.39996323;
        float w = exp(-0.5 * r * r / (sigma * sigma));
        sum += texture(tex, clamp((px + r * vec2(cos(a), sin(a))) / fbSize, lo, hi)).rgb * w;
        total += w;
    }
    return sum / total;
}

void main() {
    vec2 frag = gl_FragCoord.xy;
    vec4 sharp = texture(tex, frag / fbSize);
    float m0 = maskAt(frag);
    if (m0 <= 0.0) {
        fragColor = sharp; // не стекло: фон как был
        return;
    }

    vec4 G = texture(geomTex, fieldUv(frag));
    float halfYpx = max(G.r, 1.0), halfXpx = max(G.b, 1.0);
    float u = max((designHeight > 0.0 ? designHeight : 2.0 * halfYpx) / 120.0, 0.05); // px кадра на единицу

    // Всё дальше — в единицах оригинала.
    vec2 local = vec2(G.a, G.g) / u;
    vec2 halfU = vec2(halfXpx, halfYpx) / u;
    float ny = local.y / halfU.y;
    float nx = local.x / halfU.x;
    float ly = local.y;

    float e = 1.25;
    float dist = sdfAt(frag) / u;
    float dX = sdfAt(frag + vec2(e * u, 0.0)) / u;
    float dY = sdfAt(frag + vec2(0.0, e * u)) / u;
    gBevel = max(min(bevel, bevelMax / u), 2.0);
    float bev = gBevel;

    float h = height(dist);
    vec2 grad = vec2(height(dX) - h, height(dY) - h) / e;
    vec3 normal = normalize(vec3(-grad * 42.0, 1.0));
    float depth = clamp(1.0 - h, 0.0, 1.0);
    float edge = 1.0 - smoothstep(0.0, bev * edgeBand, -dist);
    vec2 dir = normalize(vec2(dX - dist, dY - dist) + 1e-6);

    // Преломление: увеличить середину, загнуть внутрь у края, слегка расщепить цвета.
    vec2 magnified = local / (mag * h + 1.0);
    vec2 bend = -dir * refraction * pow(edge, bendCurve);
    float split = disp * 0.35;
    float lod = max(mix(blurCenter, blurEdge, pow(edge, 1.3)) + log2(max(u / 2.27, 1e-3)), 0.0);
    vec2 offR = (magnified + bend * (1.0 + split) - local) * u;
    vec2 offG = (magnified + bend - local) * u;
    vec2 offB = (magnified + bend * (1.0 - split) - local) * u;
    float lim = max(length(offR), max(length(offG), length(offB)));
    float k = lim > reachPx ? reachPx / lim : 1.0;
    vec3 glass = vec3(backdrop(frag + offR * k, lod).r, backdrop(frag + offG * k, lod).g, backdrop(frag + offB * k, lod).b);
    if (saturation != 1.0) glass = max(mix(vec3(dot(glass, vec3(0.2126, 0.7152, 0.0722))), glass, saturation), 0.0);

    // Блик сверху.
    float top = (1.0 - smoothstep(-0.05, 0.75, ny)) * (1.0 - nx * 0.12) * topRefl * 0.6 + topBase;
    glass *= dim(1.0 - vec3(1.0, 1.0, 0.72) * top);

    // Внутренняя тень: у самого края, широкая полоса слева, глубокое кольцо.
    float up = clamp(-dir.y, 0.0, 1.0);
    float right = clamp(dir.x, 0.0, 1.0);
    float left = clamp(-dir.x, 0.0, 1.0);
    float down = clamp(dir.y, 0.0, 1.0);
    float innerBand = smoothstep(bev * -0.19, bev * -0.024, dist);
    glass *= dim(1.0 - innerBand * (up + left * 0.6 + right * 0.3 + down * 0.15) * inner * 2.2);
    float deepBand = smoothstep(bev * -0.73, bev * -0.13, dist);
    glass *= dim(1.0 - deepBand * left * inner * 2.0);
    float hx = (dist + bev * 0.45) / (bev * 0.26);
    float ring = exp(-hx * hx);
    glass *= dim(1.0 - ring * (right * 0.9 + up * 0.5 + left * 0.4 + down * 0.3) * inner * 1.5);

    // Кант и френель.
    float fresnel = pow(clamp(1.0 - normal.z, 0.0, 1.0), 6.0);
    float rimW = max(1.1 / u, 1.0) * rimWidth;
    float rimLine = 1.0 - smoothstep(0.0, rimW * 1.6, abs(dist + rimW * 1.8));
    float fall = exp(-(ly / 30.0) * (ly / 30.0));
    float studio = right * right * fall * 0.9 + down * down * 0.2 + left * left * 0.55;
    float lightCos = dot(dir, normalize(lightDir + 1e-6));
    float facing = clamp(lightCos, 0.0, 1.0);
    float away = clamp(-lightCos, 0.0, 1.0);
    float aimed = facing * facing * 0.9 + away * away * 0.55;
    float lean = lightMix * 0.4;
    float rimDir = mix(studio, aimed, lean);
    float front = mix(right, facing, lean);
    glass += vec3(1.0) * (rimLine * rimDir * rim + fresnel * front * fresnelK * step(0.001, rim));

    // Каустика: тёплый свет у нижнего края.
    glass += vec3(1.0, 0.92, 0.86) * smoothstep(0.72, 0.98, depth) * down * caustic;

    fragColor = vec4(mix(sharp.rgb, clamp(glass, 0.0, 1.0), m0), sharp.a);
}
)#";
#undef LG_LAYER_MASK
#undef LG_LAYER_FIELD

    // Волна по кадру при уведомлении: всё вокруг точки стягивается к ней, отпускает,
    // и по экрану бежит гребень.
    // Перенос FRAGMENT из glass-gather.ts проекта liquid-glass
    // (MIT © 2026 Bilal Abdullah Gürşen, LICENSE-liquid-glass), который сам взят из
    // GlimmScope (glimm.dev, MIT, Noman Ijaz); через Qt-порт
    // ~/.config/quickshell/glass/shaders/gather.frag. Числа — оттуда же.
    // Отличия: гнётся живой кадр Hyprland, а не снимок экрана; mip-уровней нет, поэтому
    // дымка — 24 выборки по спирали на исходном уровне; результат не накладывается слоем
    // поверх экрана, а смешивается с кадром: mix(кадр, волна, shown).
    inline constexpr const char* WAVE_FRAGMENT = R"#(#version 300 es
precision highp float;

uniform sampler2D tex;   // кадр монитора
uniform vec2  fbSize;    // размер кадра, px
uniform float scale;     // масштаб монитора: всё ниже — в логических px
uniform vec2  uO;        // точка, от левого верхнего угла монитора
uniform float uSpan;
uniform float uReach;
uniform float uScale;
uniform float uGather;
uniform float uHaze;
uniform float uFront;
uniform float uWidth;
uniform float uRing;
uniform vec2  uLean;
uniform vec4  uWave;     // дымка, гребень, впадина, след
uniform float uSplit;
uniform vec4  uKeep;     // что оставить живым: центр и полуразмер; без размера — ничего
uniform float uKeepR;

out vec4 fragColor;

vec2 gRes;

vec4 page(vec2 p) {
    return texture(tex, clamp(p / gRes, vec2(0.5) / fbSize, vec2(1.0) - vec2(0.5) / fbSize));
}

vec4 soft(vec2 p, float r) {
    if (r < 0.4) return page(p);
    vec4 acc = page(p);
    for (int i = 1; i < 24; i++) {
        float fi = float(i);
        float a = fi * 2.39996;
        acc += page(p + vec2(cos(a), sin(a)) * sqrt(fi / 24.0) * r);
    }
    return acc / 24.0;
}

void main() {
    gRes = fbSize / scale;
    vec2 px = gl_FragCoord.xy / scale;
    vec4 base = page(px);

    vec2 d = px - uO;
    float dist = length(d);
    vec2 dir = dist > 0.001 ? d / dist : vec2(0.0);
    float within = 1.0 - smoothstep(0.6 * uReach, uReach, dist);

    float near = exp(-dist / (uLean.y * uSpan));
    vec2 move = d * uGather * uLean.x * near;
    float blur = uHaze * uWave.x * uScale * near * near * smoothstep(48.0, 48.0 + 0.22 * uSpan, dist);

    float u = (dist - uFront) / uWidth;
    float crest = exp(-u * u);
    float trough = exp(-pow(abs((u + 2.6) / 1.4), 2.0));
    move -= dir * (crest * uWave.y - trough * uWave.z) * uRing * uScale;
    blur += uWave.w * uScale * uRing * exp(-pow(abs((u * 0.5 + 0.2) / 0.9), 2.0));

    move *= within;
    blur *= within;

    float shown = smoothstep(0.2, 1.2, length(move) + blur);
    if (uKeep.z > 0.0) {
        vec2 q = abs(px - uKeep.xy) - uKeep.zw + uKeepR;
        shown *= smoothstep(-0.5, 0.5, length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - uKeepR);
    }
    if (shown <= 0.0) { fragColor = base; return; }

    vec2 sp = px + move;
    vec4 col = soft(sp, blur);
    float split = crest * uRing * uSplit * uScale * within;
    if (split > 0.3) {
        col.r = page(sp + dir * split).r;
        col.b = page(sp - dir * split).b;
    }
    fragColor = mix(base, col, shown);
}
)#";

}
