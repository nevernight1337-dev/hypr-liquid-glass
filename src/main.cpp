// hypr-liquid-glass — жидкое стекло под полупрозрачными окнами Hyprland 0.57.
//
// Как устроено. Hyprland размывает фон под окном вызовом
// CHyprGLRenderer::blurFramebuffer(ctx, source, strength, damage, context), а в context
// передаёт форму окна (SBlurContext::shape: прямоугольник, радиус, степень скругления).
// Плагин перехватывает этот вызов: даёт Hyprland размыть фон как обычно (с запасом по
// краям), затем ещё одним проходом своего шейдера рисует поверх размытого кадра стекло —
// преломление у края, блики, дисперсию — и возвращает результат вместо обычного размытия.
//
// Форма окна передаётся только при «живом» размытии, поэтому плагин ещё отвечает «да» на
// blurProviderRequiresLiveBlur(): размытие считается под каждым окном, а не берётся
// из общего заранее размытого кадра (xray / new_optimizations).
// Третий перехват, expandBlurDamage, расширяет повреждённую область на величину сдвига
// выборки, чтобы край стекла перерисовывался вместе с фоном.
//
// Все перехваты при plugin:liquid_glass:enabled = false просто зовут оригинал.
//
// Волна при уведомлении (hl.plugin.liquid_glass.wave): четвёртый перехват,
// CHyprOpenGLImpl::end, гнёт собранный кадр монитора шейдером волны, пока она идёт,
// и заказывает перерисовку всего монитора на следующий кадр. Вне волны — только оригинал.
//
// Стекло под слоями оболочки (plugin:liquid_glass:layer_*): пятый перехват,
// IElementRenderer::drawTex, запоминает, какой элемент сейчас рисуется. Если это слой
// с namespace по layer_namespace, перехват размытия рисует стекло другим шейдером:
// форма — не прямоугольник слоя, а его альфа (α > layer_threshold), линза — по краю маски.

#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/render/GLRenderer.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Context.hpp>
#include <hyprland/src/render/gl/GLFramebuffer.hpp>
#include <hyprland/src/render/blur/Provider.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/config/values/types/FloatValue.hpp>
#include <hyprland/src/config/values/types/BoolValue.hpp>
#include <hyprland/src/config/values/types/StringValue.hpp>
#include <hyprland/src/render/pass/TexPassElement.hpp>
#include <hyprland/src/render/ElementRenderer.hpp>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/debug/log/Logger.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/state/MonitorQuery.hpp>
#include <hyprland/src/ipc/s1/S1.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

#include <GLES3/gl32.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <sstream>
#include <optional>
#include <regex>
#include <unordered_map>
#include <cstdio>
#include <cstring>
#include <memory>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <cstdlib>
#include <cmath>
#include <string>
#include <vector>

#include "shaders.hpp"
#include "glass_frag.hpp"

using namespace Render;
using namespace Render::GL;

namespace {

    HANDLE g_handle = nullptr;

    // ------------------------------------------------------------------ настройки
    // В hyprland.lua: hl.config({ plugin = { liquid_glass = { refraction = 30, ... } } })
    struct SFloatOpt {
        const char* name;
        const char* description;
        float       def, min, max;
    };

    enum eOpt : uint8_t {
        O_REFRACTION = 0,
        O_BEVEL,
        O_EDGE_BAND,
        O_BEND_CURVE,
        O_MAGNIFY,
        O_DISPERSION,
        O_CLARITY,
        O_EDGE_CLARITY,
        O_RIM,
        O_RIM_WIDTH,
        O_FRESNEL,
        O_INNER,
        O_REFLECTION,
        O_REFLECTION_BASE,
        O_CAUSTIC,
        O_SATURATION,
        O_LIGHT_ANGLE,
        O_LIGHT_MIX,
        O_LAST,
    };

    // Значения по умолчанию взяты из GlassSurface.qml оболочки (сила 1, liquid 1),
    // фаска и преломление подобраны под большие окна.
    constexpr SFloatOpt FLOAT_OPTS[O_LAST] = {
        {"plugin:liquid_glass:refraction", "сила преломления у края, px", 32.F, 0.F, 200.F},
        {"plugin:liquid_glass:bevel", "ширина фаски-линзы, px", 28.F, 1.F, 400.F},
        {"plugin:liquid_glass:edge_band", "доля фаски, где фон загибается", 0.35F, 0.01F, 1.F},
        {"plugin:liquid_glass:bend_curve", "крутизна загиба", 1.6F, 0.05F, 8.F},
        {"plugin:liquid_glass:magnify", "увеличение в середине окна", 0.F, 0.F, 1.F},
        {"plugin:liquid_glass:dispersion", "дисперсия: расщепление цветов у края", 0.12F, 0.F, 2.F},
        {"plugin:liquid_glass:clarity", "середина окна: 0 — фон размыт как обычно, 1 — прозрачное стекло", 0.F, 0.F, 1.F},
        {"plugin:liquid_glass:edge_clarity", "то же у края, где фон загибается линзой", 0.6F, 0.F, 1.F},
        {"plugin:liquid_glass:rim", "яркость светлого канта по контуру", 0.55F, 0.F, 4.F},
        {"plugin:liquid_glass:rim_width", "ширина канта", 1.F, 0.05F, 10.F},
        {"plugin:liquid_glass:fresnel", "блеск френеля на фаске", 0.02F, 0.F, 2.F},
        {"plugin:liquid_glass:inner", "внутренняя тень у края", 0.1F, 0.F, 2.F},
        {"plugin:liquid_glass:reflection", "блик сверху", 0.15F, 0.F, 2.F},
        {"plugin:liquid_glass:reflection_base", "ровный блик по всему окну", 0.02F, 0.F, 1.F},
        {"plugin:liquid_glass:caustic", "тёплая каустика у нижнего края", 0.08F, 0.F, 2.F},
        {"plugin:liquid_glass:saturation", "насыщенность фона под стеклом", 1.F, 0.F, 3.F},
        {"plugin:liquid_glass:light_angle", "направление света, градусы (0 — вправо, 90 — вниз)", -135.F, -360.F, 360.F},
        {"plugin:liquid_glass:light_mix", "0 — «студийный» свет, 1 — свет по light_angle", 0.F, 0.F, 1.F},
    };

    struct {
        SP<Config::Values::CBoolValue>               enabled;
        SP<Config::Values::CBoolValue>               windowsOnly;
        SP<Config::Values::CBoolValue>               flipY;
        SP<Config::Values::CBoolValue>               waveEnabled;
        std::vector<SP<Config::Values::CFloatValue>> floats;
        SP<Config::Values::CBoolValue>               layerGlass;
        SP<Config::Values::CStringValue>             layerNamespace;
        std::vector<SP<Config::Values::CFloatValue>> layerFloats;
    } g_cfg;

    float opt(eOpt o) {
        const auto& d = FLOAT_OPTS[o];
        if (o >= g_cfg.floats.size() || !g_cfg.floats[o])
            return d.def;
        return std::clamp(sc<float>(g_cfg.floats[o]->value()), d.min, d.max);
    }

    bool enabled() {
        return g_cfg.enabled && g_cfg.enabled->value();
    }

    // Наибольший сдвиг выборки, логические px. Дисперсия добавляет к загибу ±35 %·disp.
    float maxShiftLogical() {
        return opt(O_REFRACTION) * (1.F + opt(O_DISPERSION) * 0.35F) + 2.F;
    }

    // ------------------------------------------------------------------ настройки стекла слоёв
    // Глобально: plugin.liquid_glass.layer_refraction и т. д. Для отдельного слоя — ключами
    // в его namespace: «quickshell-glass refraction=30 height=48» (ключ без layer_).
    // Размеры оптики — в дизайн-единицах liquid-glass: элемент высотой 120 единиц (как
    // unit в GlassSurface.qml), значения по умолчанию — оттуда же (сила света 1, liquid 1).
    enum eLayerOpt : uint8_t {
        L_REFRACTION = 0,
        L_BEVEL,
        L_BEVEL_MAX,
        L_EDGE_BAND,
        L_BEND_CURVE,
        L_MAGNIFY,
        L_DISPERSION,
        L_BLUR,
        L_BLUR_EDGE,
        L_FROST,
        L_RIM,
        L_RIM_WIDTH,
        L_FRESNEL,
        L_INNER,
        L_REFLECTION,
        L_REFLECTION_BASE,
        L_CAUSTIC,
        L_SATURATION,
        L_LIGHT_MIX,
        L_THRESHOLD,
        L_REACH,
        L_HEIGHT,
        L_LAST,
    };

    struct SLayerOpt {
        const char* key; // ключ в namespace; в hl.config — layer_<key>
        const char* name;
        const char* description;
        float       def, min, max;
    };

    constexpr SLayerOpt LAYER_OPTS[L_LAST] = {
        {"refraction", "plugin:liquid_glass:layer_refraction", "слои: загиб фона у края, единиц (высота элемента = 120)", 44.F, 0.F, 200.F},
        {"bevel", "plugin:liquid_glass:layer_bevel", "слои: ширина фаски-линзы, единиц", 50.4F, 2.F, 120.F},
        {"bevel_max", "plugin:liquid_glass:layer_bevel_max", "слои: предел ширины фаски, px", 40.F, 2.F, 64.F},
        {"edge_band", "plugin:liquid_glass:layer_edge_band", "слои: доля фаски, где фон загибается", 0.35F, 0.01F, 1.F},
        {"bend_curve", "plugin:liquid_glass:layer_bend_curve", "слои: крутизна загиба", 1.6F, 0.05F, 16.F},
        {"magnify", "plugin:liquid_glass:layer_magnify", "слои: увеличение в середине", 0.F, 0.F, 1.F},
        {"dispersion", "plugin:liquid_glass:layer_dispersion", "слои: расщепление цветов у края", 0.12F, 0.F, 2.F},
        {"blur", "plugin:liquid_glass:layer_blur", "слои: размытие фона в середине, уровень (как mip)", 0.35F, 0.F, 6.F},
        {"blur_edge", "plugin:liquid_glass:layer_blur_edge", "слои: размытие фона у края, уровень", 2.2F, 0.F, 6.F},
        {"frost", "plugin:liquid_glass:layer_frost", "слои: матовость, px (сигма)", 0.F, 0.F, 24.F},
        {"rim", "plugin:liquid_glass:layer_rim", "слои: яркость светлого канта", 0.55F, 0.F, 4.F},
        {"rim_width", "plugin:liquid_glass:layer_rim_width", "слои: ширина канта", 1.F, 0.05F, 10.F},
        {"fresnel", "plugin:liquid_glass:layer_fresnel", "слои: блеск френеля на фаске", 0.02F, 0.F, 2.F},
        {"inner", "plugin:liquid_glass:layer_inner", "слои: внутренняя тень у края", 0.1F, 0.F, 2.F},
        {"reflection", "plugin:liquid_glass:layer_reflection", "слои: блик-затенение сверху", 0.3F, 0.F, 2.F},
        {"reflection_base", "plugin:liquid_glass:layer_reflection_base", "слои: ровный блик", 0.02F, 0.F, 1.F},
        {"caustic", "plugin:liquid_glass:layer_caustic", "слои: тёплая каустика у нижнего края", 0.08F, 0.F, 2.F},
        {"saturation", "plugin:liquid_glass:layer_saturation", "слои: насыщенность фона под стеклом", 1.F, 0.F, 3.F},
        {"light_mix", "plugin:liquid_glass:layer_light_mix", "слои: 0 — «студийный» свет, 1 — по light_angle", 0.F, 0.F, 1.F},
        {"threshold", "plugin:liquid_glass:layer_threshold", "слои: альфа выше порога — стекло", 0.05F, 0.F, 0.95F},
        {"reach", "plugin:liquid_glass:layer_reach", "слои: предел сдвига фона, px", 48.F, 4.F, 160.F},
        {"height", "plugin:liquid_glass:layer_height", "слои: высота элемента для единиц, px; 0 — своя у каждого элемента", 0.F, 0.F, 4000.F},
    };

    using SLayerParams = std::array<float, L_LAST>;

    float layerOptGlobal(eLayerOpt o) {
        const auto& d = LAYER_OPTS[o];
        if (o >= g_cfg.layerFloats.size() || !g_cfg.layerFloats[o])
            return d.def;
        return std::clamp(sc<float>(g_cfg.layerFloats[o]->value()), d.min, d.max);
    }

    // Ключи key=value из namespace слоя; разбор кэшируется по строке namespace.
    struct SNsInfo {
        std::array<std::optional<float>, L_LAST> overrides;
    };

    const SNsInfo& nsInfo(const std::string& ns) {
        static std::unordered_map<std::string, SNsInfo> cache;
        if (const auto IT = cache.find(ns); IT != cache.end())
            return IT->second;
        if (cache.size() > 256)
            cache.clear();

        SNsInfo info;
        size_t  pos = 0;
        while (pos < ns.size()) {
            const auto END = ns.find_first_of(" \t,;", pos);
            const auto TOK = ns.substr(pos, END == std::string::npos ? std::string::npos : END - pos);
            pos            = END == std::string::npos ? ns.size() : END + 1;
            const auto EQ  = TOK.find('=');
            if (EQ == std::string::npos)
                continue;
            const auto KEY = TOK.substr(0, EQ);
            for (int i = 0; i < L_LAST; ++i) {
                if (KEY != LAYER_OPTS[i].key)
                    continue;
                try {
                    info.overrides[i] = std::clamp(std::stof(TOK.substr(EQ + 1)), LAYER_OPTS[i].min, LAYER_OPTS[i].max);
                } catch (...) {}
            }
        }
        return cache.emplace(ns, std::move(info)).first->second;
    }

    SLayerParams layerParams(const std::string& ns) {
        const auto&  INFO = nsInfo(ns);
        SLayerParams p;
        for (int i = 0; i < L_LAST; ++i)
            p[i] = INFO.overrides[i].value_or(layerOptGlobal(sc<eLayerOpt>(i)));
        return p;
    }

    // Насколько далеко шейдер слоя читает кадр от пикселя, логические px.
    float layerMaxShift(const SLayerParams& p) {
        return p[L_REACH] + 2.2F * p[L_FROST] + 2.F;
    }

    // Подходит ли слой под plugin:liquid_glass:layer_namespace. Регулярное выражение должно
    // совпасть со всей строкой namespace — как в layer rules Hyprland (там RE2::FullMatch).
    // Выражение и ответы кэшируются.
    bool layerMatches(const std::string& ns) {
        if (!g_cfg.layerGlass || !g_cfg.layerGlass->value() || !g_cfg.layerNamespace)
            return false;
        static std::string                           pattern;
        static std::optional<std::regex>             re;
        static std::unordered_map<std::string, bool> answers;
        const auto                                   PAT = g_cfg.layerNamespace->value();
        if (PAT != pattern || !re) {
            pattern = PAT;
            answers.clear();
            try {
                re = std::regex(PAT, std::regex::ECMAScript);
            } catch (...) {
                re.reset();
                LOG(Log::ERR, "[liquid-glass] layer_namespace: неверное регулярное выражение «{}»", PAT);
            }
        }
        if (!re || PAT.empty() || PAT == "[[EMPTY]]")
            return false;
        if (const auto IT = answers.find(ns); IT != answers.end())
            return IT->second;
        if (answers.size() > 256)
            answers.clear();
        return answers[ns] = std::regex_match(ns, *re);
    }

    // ------------------------------------------------------------------ шейдер
    enum eUniform : uint8_t {
        U_TEX = 0,
        U_SHARP_TEX,
        U_FB_SIZE,
        U_BOX,
        U_SCALE,
        U_RADIUS,
        U_ROUND_POWER,
        U_FLIP_Y,
        U_REFRACT,
        U_BEVEL,
        U_EDGE_BAND,
        U_BEND_CURVE,
        U_MAG,
        U_DISP,
        U_MAX_SHIFT,
        U_CLARITY,
        U_EDGE_CLARITY,
        U_RIM,
        U_RIM_WIDTH,
        U_FRESNEL,
        U_INNER,
        U_TOP_REFL,
        U_TOP_BASE,
        U_CAUSTIC,
        U_SATURATION,
        U_LIGHT_DIR,
        U_LIGHT_MIX,
        U_LAST,
    };

    constexpr const char* UNIFORM_NAMES[U_LAST] = {
        "tex",     "sharpTex", "fbSize", "box",      "scale", "radius",  "roundPower", "flipY", "refraction", "bevel",     "edgeBand", "bendCurve", "mag",
        "disp",    "maxShift", "clarity", "edgeClarity", "rim",     "rimWidth", "fresnelK", "inner", "topRefl", "topBase",    "caustic",    "saturation", "lightDir", "lightMix",
    };

    struct {
        GLuint program = 0;
        GLuint vao     = 0;
        GLint  loc[U_LAST]{};
        bool   failed = false; // не собрался — больше не пытаемся, работает обычное размытие
    } g_gl;

    GLuint compileStage(GLenum type, const char* src) {
        const GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[4096] = {};
            glGetShaderInfoLog(s, sizeof(log), nullptr, log);
            LOG(Log::ERR, "[liquid-glass] шейдер не собрался: {}", log);
            glDeleteShader(s);
            return 0;
        }
        return s;
    }

    // Собирает программу из двух стадий; 0 — не собралась (подробности в логе Hyprland).
    GLuint linkProgram(const char* vsSrc, const char* fsSrc) {
        const GLuint vs = compileStage(GL_VERTEX_SHADER, vsSrc);
        const GLuint fs = vs ? compileStage(GL_FRAGMENT_SHADER, fsSrc) : 0;
        if (!vs || !fs) {
            if (vs)
                glDeleteShader(vs);
            HyprlandAPI::addNotification(g_handle, "[liquid-glass] шейдер не собрался, подробности в логе Hyprland", CHyprColor{1.0, 0.3, 0.3, 1.0}, 8000);
            return 0;
        }

        const GLuint prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        glDetachShader(prog, vs);
        glDetachShader(prog, fs);
        glDeleteShader(vs);
        glDeleteShader(fs);

        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[4096] = {};
            glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
            LOG(Log::ERR, "[liquid-glass] программа не слинковалась: {}", log);
            glDeleteProgram(prog);
            return 0;
        }
        return prog;
    }

    bool ensureVao() {
        if (!g_gl.vao)
            glGenVertexArrays(1, &g_gl.vao);
        return g_gl.vao != 0;
    }

    bool ensureProgram() {
        if (g_gl.program)
            return true;
        if (g_gl.failed)
            return false;

        const GLuint prog = linkProgram(LiquidGlass::Shaders::VERTEX, LiquidGlass::Shaders::FRAGMENT);
        if (!prog || !ensureVao()) {
            if (prog)
                glDeleteProgram(prog);
            g_gl.failed = true;
            return false;
        }

        for (int i = 0; i < U_LAST; ++i)
            g_gl.loc[i] = glGetUniformLocation(prog, UNIFORM_NAMES[i]);

        g_gl.program = prog;
        LOG(Log::INFO, "[liquid-glass] шейдер стекла собран");
        return true;
    }

    void destroyWaveProgram();

    // Программы стекла слоёв: поле расстояний, геометрия элемента, само стекло.
    enum eLayerUniform : uint8_t {
        LU_TEX = 0,
        LU_SDF_TEX,
        LU_GEOM_TEX,
        LU_MASK_TEX,
        LU_BOX,
        LU_UV_RECT,
        LU_OPAQUE_MASK,
        LU_THR,
        LU_FIELD_SPAN,
        LU_FIELD_TEXEL,
        LU_FIELD_MAX,
        LU_FB_SIZE,
        LU_SCALE,
        LU_DESIGN_HEIGHT,
        LU_REFRACTION,
        LU_BEVEL,
        LU_BEVEL_MAX,
        LU_EDGE_BAND,
        LU_BEND_CURVE,
        LU_MAG,
        LU_DISP,
        LU_BLUR_CENTER,
        LU_BLUR_EDGE,
        LU_FROST,
        LU_REACH,
        LU_RIM,
        LU_RIM_WIDTH,
        LU_FRESNEL,
        LU_INNER,
        LU_TOP_REFL,
        LU_TOP_BASE,
        LU_CAUSTIC,
        LU_SATURATION,
        LU_LIGHT_DIR,
        LU_LIGHT_MIX,
        LU_DS,
        LU_RCAP,
        LU_LAST,
    };
    constexpr const char* LAYER_UNIFORM_NAMES[LU_LAST] = {
        "tex",        "sdfTex",     "geomTex",   "maskTex",  "box",      "uvRect",  "opaqueMask", "thr",      "fieldSpan", "fieldTexel",
        "fieldMax",   "fbSize",     "scale",     "designHeight", "refraction", "bevel", "bevelMax",  "edgeBand", "bendCurve", "mag",
        "disp",       "blurCenter", "blurEdge",  "frost",    "reachPx",  "rim",     "rimWidth",   "fresnelK", "inner",     "topRefl",
        "topBase",    "caustic",    "saturation", "lightDir", "lightMix", "ds",     "rcap",
    };

    struct SLayerProgram {
        GLuint program = 0;
        GLint  loc[LU_LAST]{};
    };

    struct {
        SLayerProgram sdf, geom, glass;
        GLuint        fbo[2] = {0, 0}, tex[2] = {0, 0}; // поле расстояний, геометрия
        int           w = 0, h = 0;
        bool          failed = false;
    } g_layerGl;

    bool linkLayerProgram(SLayerProgram& out, const char* fs) {
        out.program = linkProgram(LiquidGlass::Shaders::VERTEX, fs);
        if (!out.program)
            return false;
        for (int i = 0; i < LU_LAST; ++i)
            out.loc[i] = glGetUniformLocation(out.program, LAYER_UNIFORM_NAMES[i]);
        return true;
    }

    void destroyLayerGl() {
        for (auto* pr : {&g_layerGl.sdf, &g_layerGl.geom, &g_layerGl.glass})
            if (pr->program)
                glDeleteProgram(pr->program);
        if (g_layerGl.fbo[0])
            glDeleteFramebuffers(2, g_layerGl.fbo);
        if (g_layerGl.tex[0])
            glDeleteTextures(2, g_layerGl.tex);
        const bool FAILED = g_layerGl.failed;
        g_layerGl         = {};
        g_layerGl.failed  = FAILED;
    }

    bool ensureLayerProgram() {
        if (g_layerGl.glass.program)
            return true;
        if (g_layerGl.failed)
            return false;
        namespace S = LiquidGlass::Shaders;
        if (!linkLayerProgram(g_layerGl.sdf, S::LAYER_SDF_FRAGMENT) || !linkLayerProgram(g_layerGl.geom, S::LAYER_GEOM_FRAGMENT) ||
            !linkLayerProgram(g_layerGl.glass, S::LAYER_FRAGMENT) || !ensureVao()) {
            g_layerGl.failed = true;
            destroyLayerGl();
            return false;
        }
        LOG(Log::INFO, "[liquid-glass] шейдеры стекла слоёв собраны");
        return true;
    }

    // Буферы поля (RGBA16F): не меньше w×h, растут по мере надобности. false — не получилось.
    bool ensureField(int w, int h) {
        if (g_layerGl.fbo[0] && w <= g_layerGl.w && h <= g_layerGl.h)
            return true;
        w = std::max(w, g_layerGl.w);
        h = std::max(h, g_layerGl.h);
        if (!g_layerGl.tex[0])
            glGenTextures(2, g_layerGl.tex);
        if (!g_layerGl.fbo[0])
            glGenFramebuffers(2, g_layerGl.fbo);
        bool ok = true;
        for (int i = 0; i < 2; ++i) {
            glBindTexture(GL_TEXTURE_2D, g_layerGl.tex[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            g_pHyprOpenGL->bindFramebuffer(GL_FRAMEBUFFER, g_layerGl.fbo[i]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_layerGl.tex[i], 0);
            ok = ok && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        }
        if (!ok) {
            LOG(Log::ERR, "[liquid-glass] буферы поля слоя (RGBA16F) не собрались, стекло слоёв выключено");
            HyprlandAPI::addNotification(g_handle, "[liquid-glass] RGBA16F не поддерживается: стекло слоёв выключено", CHyprColor{1.0, 0.6, 0.2, 1.0}, 8000);
            g_layerGl.w = g_layerGl.h = 0;
            g_layerGl.failed          = true;
            return false;
        }
        g_layerGl.w = w;
        g_layerGl.h = h;
        return true;
    }

    namespace Exact {
        void destroy();
    }

    void destroyProgram() {
        if (g_pHyprOpenGL)
            g_pHyprOpenGL->makeEGLCurrent();
        destroyWaveProgram();
        Exact::destroy();
        destroyLayerGl();
        if (g_gl.program)
            glDeleteProgram(g_gl.program);
        if (g_gl.vao)
            glDeleteVertexArrays(1, &g_gl.vao);
        g_gl.program = 0;
        g_gl.vao     = 0;
    }

    // ------------------------------------------------------------------ проход стекла
    // Рисует стекло в новый рабочий буфер: фон — blurred (размытый) и source (резкий).
    // Состояние GL, которое Hyprland кэширует у себя (программа, смешивание, ножницы,
    // активный текстурный блок), меняется только его же методами или возвращается как было.
    SP<IFramebuffer> drawGlass(CRenderContext& ctx, const SP<IFramebuffer>& source, const SP<IFramebuffer>& blurred, const CRegion& damage,
                               const SBlurShape& shape) {
        const auto MONITOR = ctx.m_data.pMonitor;
        if (!MONITOR || !g_pHyprOpenGL || !g_pHyprRenderer)
            return blurred;

        const auto target = dynamicPointerCast<CGLFramebuffer>(g_pHyprRenderer->getWorkBuffer(ctx));
        if (!target || target == blurred || target == source)
            return blurred;

        const auto blurredTex = blurred->getTexture();
        const auto sharpTex   = source->getTexture();
        if (!blurredTex || !sharpTex)
            return blurred;

        if (!ensureProgram())
            return blurred;

        const float  SCALE  = std::max(sc<float>(MONITOR->m_scale), 0.1F);
        const auto   FBSIZE = MONITOR->m_transformedSize;

        const bool   BLENDBEFORE = g_pHyprOpenGL->blendEnabled();
        GLint        prevProgram = 0, prevVao = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);

        target->bind();
        g_pHyprOpenGL->blend(false);
        g_pHyprOpenGL->setCapStatus(GL_STENCIL_TEST, false);

        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE1);
        sharpTex->bind();
        sharpTex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
        blurredTex->bind();
        blurredTex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);

        glUseProgram(g_gl.program);
        const auto& L = g_gl.loc;
        glUniform1i(L[U_TEX], 0);
        glUniform1i(L[U_SHARP_TEX], 1);
        glUniform2f(L[U_FB_SIZE], sc<float>(FBSIZE.x), sc<float>(FBSIZE.y));
        glUniform4f(L[U_BOX], sc<float>(shape.box.x), sc<float>(shape.box.y), sc<float>(shape.box.width), sc<float>(shape.box.height));
        glUniform1f(L[U_SCALE], SCALE);
        glUniform1f(L[U_RADIUS], std::max(shape.radius, 0.F));
        glUniform1f(L[U_ROUND_POWER], std::max(shape.roundingPower, 1.F));
        glUniform1f(L[U_FLIP_Y], g_cfg.flipY && g_cfg.flipY->value() ? 1.F : 0.F);
        glUniform1f(L[U_REFRACT], opt(O_REFRACTION));
        glUniform1f(L[U_BEVEL], opt(O_BEVEL));
        glUniform1f(L[U_EDGE_BAND], opt(O_EDGE_BAND));
        glUniform1f(L[U_BEND_CURVE], opt(O_BEND_CURVE));
        glUniform1f(L[U_MAG], opt(O_MAGNIFY));
        glUniform1f(L[U_DISP], opt(O_DISPERSION));
        glUniform1f(L[U_MAX_SHIFT], maxShiftLogical());
        glUniform1f(L[U_CLARITY], opt(O_CLARITY));
        glUniform1f(L[U_EDGE_CLARITY], opt(O_EDGE_CLARITY));
        glUniform1f(L[U_RIM], opt(O_RIM));
        glUniform1f(L[U_RIM_WIDTH], opt(O_RIM_WIDTH));
        glUniform1f(L[U_FRESNEL], opt(O_FRESNEL));
        glUniform1f(L[U_INNER], opt(O_INNER));
        glUniform1f(L[U_TOP_REFL], opt(O_REFLECTION));
        glUniform1f(L[U_TOP_BASE], opt(O_REFLECTION_BASE));
        glUniform1f(L[U_CAUSTIC], opt(O_CAUSTIC));
        glUniform1f(L[U_SATURATION], opt(O_SATURATION));
        const float ANGLE = opt(O_LIGHT_ANGLE) * sc<float>(M_PI) / 180.F;
        glUniform2f(L[U_LIGHT_DIR], std::cos(ANGLE), std::sin(ANGLE));
        glUniform1f(L[U_LIGHT_MIX], opt(O_LIGHT_MIX));

        glBindVertexArray(g_gl.vao);
        damage.forEachRect([&ctx](const auto& RECT) {
            g_pHyprOpenGL->scissor(ctx, &RECT, false /* область уже в пикселях кадра */);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        });

        glBindVertexArray(sc<GLuint>(prevVao));
        glUseProgram(sc<GLuint>(prevProgram));
        g_pHyprOpenGL->blend(BLENDBEFORE);

        return target;
    }

    // ------------------------------------------------------------------ проход стекла слоя
    // Три прохода (см. LAYER_* в shaders.hpp): поле расстояний и геометрия — в маленькие
    // буферы на весь слой, стекло — в рабочий буфер кадра по damage. Фон — source, кадр под
    // слоем без размытия: размытие Hyprland для таких слоёв не считается вовсе.
    SP<IFramebuffer> drawLayerGlass(CRenderContext& ctx, const SP<IFramebuffer>& source, const CRegion& damage, const CBox& box, const SP<ITexture>& mask,
                                    const SLayerParams& p) {
        const auto MONITOR = ctx.m_data.pMonitor;
        if (!MONITOR || !g_pHyprOpenGL || !g_pHyprRenderer)
            return nullptr;

        const auto target = dynamicPointerCast<CGLFramebuffer>(g_pHyprRenderer->getWorkBuffer(ctx));
        if (!target || target == source)
            return nullptr;
        const auto sharpTex = source->getTexture();
        if (!sharpTex || !ensureLayerProgram())
            return nullptr;

        Vector2D uvTL = ctx.m_data.primarySurfaceUVTopLeft, uvBR = ctx.m_data.primarySurfaceUVBottomRight;
        if (uvTL.x < 0 || uvTL.y < 0 || uvBR.x < 0 || uvBR.y < 0) {
            uvTL = {0, 0};
            uvBR = {1, 1};
        }

        const float SCALE  = std::max(sc<float>(MONITOR->m_scale), 0.1F);
        const auto  FBSIZE = MONITOR->m_transformedSize;
        const int   DS     = std::clamp(sc<int>(std::round(3.F * SCALE)), 2, 6);
        const int   FW     = std::max(1, sc<int>(std::ceil(box.width / DS)));
        const int   FH     = std::max(1, sc<int>(std::ceil(box.height / DS)));
        const float RCAP   = std::clamp(std::max(p[L_BEVEL_MAX] * 1.25F, 48.F) * SCALE, 16.F, 160.F);

        const bool  BLENDBEFORE = g_pHyprOpenGL->blendEnabled();
        GLint       prevProgram = 0, prevVao = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);
        auto restore = [&] {
            g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
            glBindVertexArray(sc<GLuint>(prevVao));
            glUseProgram(sc<GLuint>(prevProgram));
            g_pHyprOpenGL->blend(BLENDBEFORE);
        };

        g_pHyprOpenGL->blend(false);
        g_pHyprOpenGL->setCapStatus(GL_STENCIL_TEST, false);
        if (!ensureField(FW, FH)) {
            target->bind();
            restore();
            return nullptr;
        }

        // Общие униформы трёх программ.
        const float ANGLE = opt(O_LIGHT_ANGLE) * sc<float>(M_PI) / 180.F;
        auto        common = [&](const SLayerProgram& pr) {
            const auto& L = pr.loc;
            glUseProgram(pr.program);
            glUniform1i(L[LU_TEX], 0);
            glUniform1i(L[LU_SDF_TEX], 3);
            glUniform1i(L[LU_GEOM_TEX], 4);
            glUniform1i(L[LU_MASK_TEX], 2);
            glUniform4f(L[LU_BOX], sc<float>(box.x), sc<float>(box.y), sc<float>(box.width), sc<float>(box.height));
            glUniform4f(L[LU_UV_RECT], sc<float>(uvTL.x), sc<float>(uvTL.y), sc<float>(uvBR.x), sc<float>(uvBR.y));
            glUniform1f(L[LU_OPAQUE_MASK], mask->m_type == TEXTURE_RGBX ? 1.F : 0.F);
            glUniform1f(L[LU_THR], p[L_THRESHOLD]);
            glUniform2f(L[LU_FIELD_SPAN], sc<float>(g_layerGl.w * DS), sc<float>(g_layerGl.h * DS));
            glUniform2f(L[LU_FIELD_TEXEL], 1.F / sc<float>(g_layerGl.w), 1.F / sc<float>(g_layerGl.h));
            glUniform2f(L[LU_FIELD_MAX], (sc<float>(FW) - 0.5F) / sc<float>(g_layerGl.w), (sc<float>(FH) - 0.5F) / sc<float>(g_layerGl.h));
            glUniform1f(L[LU_DS], sc<float>(DS));
            glUniform1f(L[LU_RCAP], RCAP);
            glUniform2f(L[LU_FB_SIZE], sc<float>(FBSIZE.x), sc<float>(FBSIZE.y));
            glUniform1f(L[LU_SCALE], SCALE);
            glUniform1f(L[LU_DESIGN_HEIGHT], p[L_HEIGHT] * SCALE);
            glUniform1f(L[LU_REFRACTION], p[L_REFRACTION]);
            glUniform1f(L[LU_BEVEL], p[L_BEVEL]);
            glUniform1f(L[LU_BEVEL_MAX], p[L_BEVEL_MAX] * SCALE);
            glUniform1f(L[LU_EDGE_BAND], p[L_EDGE_BAND]);
            glUniform1f(L[LU_BEND_CURVE], p[L_BEND_CURVE]);
            glUniform1f(L[LU_MAG], p[L_MAGNIFY]);
            glUniform1f(L[LU_DISP], p[L_DISPERSION]);
            glUniform1f(L[LU_BLUR_CENTER], p[L_BLUR]);
            glUniform1f(L[LU_BLUR_EDGE], p[L_BLUR_EDGE]);
            glUniform1f(L[LU_FROST], p[L_FROST] * SCALE);
            glUniform1f(L[LU_REACH], p[L_REACH] * SCALE);
            glUniform1f(L[LU_RIM], p[L_RIM]);
            glUniform1f(L[LU_RIM_WIDTH], p[L_RIM_WIDTH]);
            glUniform1f(L[LU_FRESNEL], p[L_FRESNEL]);
            glUniform1f(L[LU_INNER], p[L_INNER]);
            glUniform1f(L[LU_TOP_REFL], p[L_REFLECTION]);
            glUniform1f(L[LU_TOP_BASE], p[L_REFLECTION_BASE]);
            glUniform1f(L[LU_CAUSTIC], p[L_CAUSTIC]);
            glUniform1f(L[LU_SATURATION], p[L_SATURATION]);
            glUniform2f(L[LU_LIGHT_DIR], std::cos(ANGLE), std::sin(ANGLE));
            glUniform1f(L[LU_LIGHT_MIX], p[L_LIGHT_MIX]);
        };

        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE2);
        mask->bind();
        mask->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        mask->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
        sharpTex->bind();
        sharpTex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        sharpTex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);

        glBindVertexArray(g_gl.vao);
        g_pHyprOpenGL->setCapStatus(GL_SCISSOR_TEST, false);

        // Проход 1: поле расстояний.
        g_pHyprOpenGL->bindFramebuffer(GL_FRAMEBUFFER, g_layerGl.fbo[0]);
        g_pHyprOpenGL->setViewport(0, 0, FW, FH);
        common(g_layerGl.sdf);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        // Проход 2: геометрия элемента (читает поле с блока 3).
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE3);
        glBindTexture(GL_TEXTURE_2D, g_layerGl.tex[0]);
        g_pHyprOpenGL->bindFramebuffer(GL_FRAMEBUFFER, g_layerGl.fbo[1]);
        g_pHyprOpenGL->setViewport(0, 0, FW, FH);
        common(g_layerGl.geom);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        // Проход 3: стекло в рабочий буфер кадра.
        g_pHyprOpenGL->setActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_2D, g_layerGl.tex[1]);
        target->bind();
        common(g_layerGl.glass);
        damage.forEachRect([&ctx](const auto& RECT) {
            g_pHyprOpenGL->scissor(ctx, &RECT, false);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        });

        restore();
        return target;
    }


    // ------------------------------------------------------------------ точное стекло (описания от оболочки)
    // Оболочка сама знает форму и параметры каждого стекла (GlassSurface.qml) и присылает их
    // командой `liquidglass` в сокет Hyprland. Плагин рисует под слоем тот же шейдер, что
    // рисовала оболочка (glass_frag.hpp — сгенерирован из её glass.frag), с теми же униформами.
    // Фон — кадр под слоем, резкий, с mip-уровнями, как LiveCopy в оболочке.
    namespace Exact {
        struct SDesc {
            std::string                                            ns, monitor;
            float                                                  x = 0, y = 0, w = 0, h = 0; // логические px от угла слоя
            float                                                  dpr = 1, opacity = 1;
            int                                                    depth = 0; // вложенность в окне: глубже — рисуется позже
            CBox                                                   onMonitor; // где на мониторе, px кадра (для расширения damage)
            std::vector<std::pair<std::string, std::vector<float>>> u;
        };
        std::map<long, SDesc> g_descs;
        // Оболочка работает с описаниями (был ping): слои без описаний — без стекла по альфе.
        bool g_active = false;

        struct SUniform {
            GLint  loc  = -1;
            GLenum type = 0;
        };
        struct {
            GLuint                                    program = 0;
            bool                                      failed  = false;
            std::unordered_map<std::string, SUniform> uni;
            GLint                                     origin = -1, back = -1, around = -1;
            // Фон под каждым стеклом: своя текстура с mip-уровнями.
            struct SBack {
                GLuint tex = 0, fbo = 0;
                int    w = 0, h = 0;
            };
            std::unordered_map<long, SBack> backs;
        } gl;

        bool ensureProgram() {
            if (gl.program)
                return true;
            if (gl.failed)
                return false;
            const GLuint prog = linkProgram(LiquidGlass::Shaders::VERTEX, LiquidGlass::Shaders::EXACT_FRAGMENT);
            if (!prog || !ensureVao()) {
                if (prog)
                    glDeleteProgram(prog);
                gl.failed = true;
                return false;
            }
            GLint n = 0;
            glGetProgramiv(prog, GL_ACTIVE_UNIFORMS, &n);
            for (GLint i = 0; i < n; ++i) {
                char    name[128];
                GLsizei len  = 0;
                GLint   size = 0;
                GLenum  type = 0;
                glGetActiveUniform(prog, i, sizeof(name), &len, &size, &type, name);
                gl.uni[std::string(name, len)] = {glGetUniformLocation(prog, name), type};
            }
            gl.origin  = glGetUniformLocation(prog, "uOrigin");
            gl.back    = glGetUniformLocation(prog, "uBack");
            gl.around  = glGetUniformLocation(prog, "uAround");
            gl.program = prog;
            LOG(Log::INFO, "[liquid-glass] шейдер точного стекла собран, униформ: {}", n);
            return true;
        }

        void dropBack(long id) {
            const auto it = gl.backs.find(id);
            if (it == gl.backs.end())
                return;
            if (it->second.fbo)
                glDeleteFramebuffers(1, &it->second.fbo);
            if (it->second.tex)
                glDeleteTextures(1, &it->second.tex);
            gl.backs.erase(it);
        }

        void destroy() {
            for (auto& [id, b] : gl.backs) {
                if (b.fbo)
                    glDeleteFramebuffers(1, &b.fbo);
                if (b.tex)
                    glDeleteTextures(1, &b.tex);
            }
            gl.backs.clear();
            if (gl.program)
                glDeleteProgram(gl.program);
            gl.program = 0;
            gl.uni.clear();
        }

        bool hasFor(const std::string& ns, const std::string& monitor) {
            for (const auto& [id, d] : g_descs)
                if (d.ns == ns && d.monitor == monitor)
                    return true;
            return false;
        }

        // Перерисовать место стекла: находим слой по namespace и монитору.
        void damage(SDesc& d) {
            if (!g_pHyprRenderer || !State::monitorState())
                return;
            for (const auto& MON : State::monitorState()->allMonitors()) {
                if (!MON || MON->m_name != d.monitor)
                    continue;
                for (const auto& lvl : MON->m_layerSurfaceLayers)
                    for (const auto& ref : lvl) {
                        const auto LS = ref.lock();
                        if (!LS || LS->m_namespace != d.ns)
                            continue;
                        const auto BOX = LS->logicalBox();
                        if (!BOX)
                            continue;
                        const CBox G{BOX->x + d.x, BOX->y + d.y, d.w, d.h};
                        g_pHyprRenderer->damageBox(CBox{G.x - 2, G.y - 2, G.width + 4, G.height + 4});
                        d.onMonitor = CBox{G.x - MON->m_position.x, G.y - MON->m_position.y, G.width, G.height}.scale(MON->m_scale).expand(2);
                    }
            }
        }

        // Строка: set <id> <ns> <monitor> <x> <y> <w> <h> <dpr> <opacity> <depth> <имя>=<числа через запятую> …
        // ---- приём описаний
        // Описание кадра оболочка пишет до того, как Qt отрисует и закоммитит этот кадр слоя.
        // Поэтому новое описание ждёт ближайшего коммита своего слоя (см. hkLayerCommit) и
        // применяется вместе с ним: стекло и содержимое слоя меняются в одном кадре.
        // Если слой не коммитит (двинулось только стекло), описание применяется по таймеру.
        using clock = std::chrono::steady_clock;
        struct SPending {
            std::optional<SDesc> desc; // пусто — удалить
            std::string          ns;
            clock::time_point    at;
        };
        std::map<long, SPending> g_pending;
        wl_event_source*         g_pendingTimer = nullptr;
        constexpr int            PENDING_MAX_MS = 16;

        bool                     trace() {
            static const bool T = getenv("LIQUID_GLASS_TRACE");
            return T;
        }
        double nowMs() {
            return std::chrono::duration<double, std::milli>(clock::now().time_since_epoch()).count();
        }

        void apply(long id, SPending& p) {
            if (const auto it = g_descs.find(id); it != g_descs.end()) {
                damage(it->second);
                if (!p.desc)
                    g_descs.erase(it);
            }
            if (p.desc) {
                damage(*p.desc);
                g_descs[id] = std::move(*p.desc);
            }
        }

        // Применить ждущие описания слоя ns (пустая строка — все); older — только старше стольких мс.
        int promote(const std::string& ns, int olderMs = -1) {
            const auto NOW = clock::now();
            int        n   = 0;
            for (auto it = g_pending.begin(); it != g_pending.end();) {
                const bool NS  = ns.empty() || it->second.ns == ns;
                const bool OLD = olderMs < 0 || NOW - it->second.at >= std::chrono::milliseconds(olderMs);
                if (NS && OLD) {
                    apply(it->first, it->second);
                    it = g_pending.erase(it);
                    ++n;
                } else
                    ++it;
            }
            return n;
        }

        int onPendingTimer(void*) {
            const int N = promote("", PENDING_MAX_MS - 1);
            if (trace() && N)
                std::fprintf(stderr, "[lg-trace] %.3f timeout n=%d\n", nowMs(), N);
            if (!g_pending.empty() && g_pendingTimer)
                wl_event_source_timer_update(g_pendingTimer, PENDING_MAX_MS);
            return 0;
        }

        void queue(long id, std::optional<SDesc> d) {
            std::string ns;
            if (d)
                ns = d->ns;
            else if (const auto it = g_descs.find(id); it != g_descs.end())
                ns = it->second.ns;
            else if (const auto it = g_pending.find(id); it != g_pending.end())
                ns = it->second.ns;
            if (trace())
                std::fprintf(stderr, "[lg-trace] %.3f desc id=%ld ns=%s%s x=%.1f w=%.1f\n", nowMs(), id, ns.c_str(), d ? "" : " del", d ? d->x : 0.F, d ? d->w : 0.F);
            const bool WAS_EMPTY = g_pending.empty();
            // Пришло новое, а прежнее ещё ждёт: прежнее уже не покажем — заменяем, время оставляем.
            auto& p = g_pending[id];
            if (!p.desc && p.ns.empty())
                p.at = clock::now();
            p.ns   = ns;
            p.desc = std::move(d);
            if (WAS_EMPTY && g_pendingTimer)
                wl_event_source_timer_update(g_pendingTimer, PENDING_MAX_MS);
            if (!g_pendingTimer) // нет цикла событий (не должно быть) — сразу
                promote("");
        }

        std::string parseSet(std::istringstream& in) {
            long  id = 0;
            SDesc d;
            if (!(in >> id >> d.ns >> d.monitor >> d.x >> d.y >> d.w >> d.h >> d.dpr >> d.opacity >> d.depth))
                return "плохая строка set";
            std::string tok;
            while (in >> tok) {
                const auto EQ = tok.find('=');
                if (EQ == std::string::npos || EQ == 0)
                    continue;
                std::vector<float> v;
                size_t             pos = EQ + 1;
                while (pos <= tok.size()) {
                    const auto COMMA = tok.find(',', pos);
                    const auto PART  = tok.substr(pos, COMMA == std::string::npos ? std::string::npos : COMMA - pos);
                    if (!PART.empty())
                        v.push_back(std::strtof(PART.c_str(), nullptr));
                    if (COMMA == std::string::npos)
                        break;
                    pos = COMMA + 1;
                }
                d.u.emplace_back(tok.substr(0, EQ), std::move(v));
            }
            d.dpr = std::max(d.dpr, 0.1F);
            queue(id, std::move(d));
            return "";
        }

        // Одна строка протокола: set … / del <id> / reset. Возвращает ошибку или "".
        std::string handleLine(const std::string& line) {
            std::istringstream in(line);
            std::string        op;
            if (!(in >> op))
                return "";
            if (op == "set")
                return parseSet(in);
            if (op == "del") {
                long id = 0;
                if (in >> id)
                    queue(id, std::nullopt);
                // текстуру фона удаляем при следующем кадре: здесь может не быть контекста GL
            } else if (op == "reset") {
                g_pending.clear();
                for (auto& [id, d] : g_descs)
                    damage(d);
                g_descs.clear();
            }
            return "";
        }

        // Команда сокета Hyprland: первая строка «liquidglass» или «liquidglass ping», дальше строки протокола.
        IPC::Socket1::SResponse onCommand(const IPC::Socket1::SRequest& req) {
            std::istringstream lines(req.command);
            std::string        line, err;
            bool               ping = false;
            std::getline(lines, line);
            {
                std::istringstream first(line);
                std::string        word, sub;
                first >> word >> sub;
                ping = sub == "ping";
                if (ping)
                    g_active = true;
            }
            while (std::getline(lines, line)) {
                err = handleLine(line);
                if (!err.empty())
                    return err + "\n";
            }
            // «liquidglass 2» — есть постоянный сокет .liquidglass.sock (см. Stream).
            return std::string(ping ? "liquidglass 2\n" : "ok\n");
        }

        // ---- постоянный сокет: $XDG_RUNTIME_DIR/hypr/<экземпляр>/.liquidglass.sock
        // Строки протокола без ответа: соединение одно на всё время работы оболочки,
        // описание уходит сразу, без установки соединения на каждый кадр.
        namespace Stream {
            struct SClient {
                int              fd  = -1;
                wl_event_source* src = nullptr;
                std::string      buf;
            };
            int                                   g_listen    = -1;
            wl_event_source*                      g_listenSrc = nullptr;
            std::string                           g_path;
            std::vector<std::unique_ptr<SClient>> g_clients;

            void                                  drop(SClient* c) {
                if (c->src)
                    wl_event_source_remove(c->src);
                if (c->fd >= 0)
                    close(c->fd);
                std::erase_if(g_clients, [c](const auto& p) { return p.get() == c; });
            }

            // Прочитать всё, что есть; false — соединение закрыто.
            bool drain(SClient* c) {
                char buf[16384];
                bool alive = true;
                while (true) {
                    const auto N = read(c->fd, buf, sizeof(buf));
                    if (N > 0) {
                        c->buf.append(buf, sc<size_t>(N));
                        continue;
                    }
                    if (N < 0 && errno == EINTR)
                        continue;
                    if (N == 0 || (N < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
                        alive = false;
                    break;
                }
                size_t start = 0;
                for (size_t nl; (nl = c->buf.find('\n', start)) != std::string::npos; start = nl + 1)
                    handleLine(c->buf.substr(start, nl - start));
                c->buf.erase(0, start);
                if (c->buf.size() > (1U << 22)) // мусор без переводов строк
                    alive = false;
                return alive;
            }

            // Перед применением на коммите: дочитать то, что клиент уже отправил.
            void drainAll() {
                std::vector<SClient*> dead;
                for (const auto& c : g_clients)
                    if (!drain(c.get()))
                        dead.push_back(c.get());
                for (auto* c : dead)
                    drop(c);
            }

            int onClient(int fd, uint32_t mask, void* data) {
                auto* c = sc<SClient*>(data);
                if (!drain(c) || (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
                    drop(c);
                return 0;
            }

            int onAccept(int fd, uint32_t mask, void*) {
                while (true) {
                    const int CFD = accept4(fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
                    if (CFD < 0)
                        break;
                    auto c = std::make_unique<SClient>();
                    c->fd  = CFD;
                    c->src = wl_event_loop_add_fd(g_pCompositor->m_wlEventLoop, CFD, WL_EVENT_READABLE, onClient, c.get());
                    g_clients.emplace_back(std::move(c));
                }
                return 0;
            }

            void start() {
                if (!g_pCompositor || !g_pCompositor->m_wlEventLoop || g_pCompositor->m_instancePath.empty())
                    return;
                g_path = g_pCompositor->m_instancePath + "/.liquidglass.sock";
                sockaddr_un addr{};
                addr.sun_family = AF_UNIX;
                if (g_path.size() >= sizeof(addr.sun_path))
                    return;
                std::strncpy(addr.sun_path, g_path.c_str(), sizeof(addr.sun_path) - 1);
                unlink(g_path.c_str());
                g_listen = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
                if (g_listen < 0)
                    return;
                if (bind(g_listen, rc<sockaddr*>(&addr), sizeof(addr)) < 0 || listen(g_listen, 8) < 0) {
                    close(g_listen);
                    g_listen = -1;
                    return;
                }
                g_listenSrc = wl_event_loop_add_fd(g_pCompositor->m_wlEventLoop, g_listen, WL_EVENT_READABLE, onAccept, nullptr);
            }

            void stop() {
                while (!g_clients.empty())
                    drop(g_clients.back().get());
                if (g_listenSrc)
                    wl_event_source_remove(g_listenSrc);
                g_listenSrc = nullptr;
                if (g_listen >= 0)
                    close(g_listen);
                g_listen = -1;
                if (!g_path.empty())
                    unlink(g_path.c_str());
            }
        }

        // Слой закоммитил кадр: дочитываем сокеты и применяем ждущие описания этого слоя.
        void onLayerCommit(const std::string& ns) {
            if (g_pending.empty() && !trace())
                return;
            Stream::drainAll();
            const int N = promote(ns);
            if (trace())
                std::fprintf(stderr, "[lg-trace] %.3f commit ns=%s applied=%d\n", nowMs(), ns.c_str(), N);
        }

        void setUniform(const std::string& name, const std::vector<float>& v) {
            const auto it = gl.uni.find(name);
            if (it == gl.uni.end() || it->second.loc < 0)
                return;
            const auto L = it->second.loc;
            auto       c = [&](size_t i) { return i < v.size() ? v[i] : 0.F; };
            switch (it->second.type) {
                case GL_FLOAT: glUniform1f(L, c(0)); break;
                case GL_FLOAT_VEC2: glUniform2f(L, c(0), c(1)); break;
                case GL_FLOAT_VEC3: glUniform3f(L, c(0), c(1), c(2)); break;
                case GL_FLOAT_VEC4: glUniform4f(L, c(0), c(1), c(2), c(3)); break;
                default: break;
            }
        }

        // Рисует стёкла слоя ns на мониторе: снаружи стёкол — фон как был (source).
        SP<IFramebuffer> draw(CRenderContext& ctx, const SP<IFramebuffer>& source, const CRegion& damage, const CBox& box, const std::string& ns) {
            const auto MONITOR = ctx.m_data.pMonitor;
            if (!MONITOR || !g_pHyprOpenGL || !g_pHyprRenderer)
                return nullptr;
            const auto target = dynamicPointerCast<CGLFramebuffer>(g_pHyprRenderer->getWorkBuffer(ctx));
            const auto src    = dynamicPointerCast<CGLFramebuffer>(source);
            if (!target || !src || target == source || !ensureProgram())
                return nullptr;

            // Удалённые стёкла: их фон больше не нужен.
            for (auto it = gl.backs.begin(); it != gl.backs.end();) {
                if (!g_descs.contains(it->first)) {
                    const long ID = it->first;
                    ++it;
                    dropBack(ID);
                } else
                    ++it;
            }

            const float SCALE  = std::max(sc<float>(MONITOR->m_scale), 0.1F);
            const auto  FBSIZE = MONITOR->m_transformedSize;
            const CBox  FULL{0, 0, FBSIZE.x, FBSIZE.y};

            const bool  BLENDBEFORE = g_pHyprOpenGL->blendEnabled();
            GLint       prevProgram = 0, prevVao = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);
            g_pHyprOpenGL->setCapStatus(GL_STENCIL_TEST, false);
            g_pHyprOpenGL->setCapStatus(GL_SCISSOR_TEST, false);

            // 1. Фон как был — во весь слой (Hyprland кладёт результат на весь box слоя).
            CRegion area{damage};
            area.intersect(box);
            g_pHyprOpenGL->bindFramebuffer(GL_READ_FRAMEBUFFER, src->getFBID());
            g_pHyprOpenGL->bindFramebuffer(GL_DRAW_FRAMEBUFFER, target->getFBID());
            area.forEachRect([](const auto& R) {
                glBlitFramebuffer(R.x1, R.y1, R.x2, R.y2, R.x1, R.y1, R.x2, R.y2, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            });

            // 2. Стёкла: сначала внешние, вложенные (кнопки на острове) — поверх.
            std::vector<std::pair<long, const SDesc*>> order;
            for (const auto& [id, d] : g_descs)
                if (d.ns == ns)
                    order.emplace_back(id, &d);
            std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.second->depth < b.second->depth; });
            for (const auto& [id, dp] : order) {
                const SDesc& d = *dp;
                if (d.ns != ns || d.monitor != MONITOR->m_name || d.w < 1 || d.h < 1 || d.opacity <= 0.003F)
                    continue;
                const CBox RECT{box.x + d.x * SCALE, box.y + d.y * SCALE, d.w * SCALE, d.h * SCALE};
                CRegion    part{damage};
                part.intersect(RECT);
                part.intersect(box);
                if (part.empty())
                    continue;

                // Фон под стеклом: копия кадра (что вне экрана — прозрачно) и mip-уровни.
                const int X0 = sc<int>(std::floor(RECT.x)), Y0 = sc<int>(std::floor(RECT.y));
                const int W = std::max(1, sc<int>(std::ceil(RECT.x + RECT.width)) - X0), H = std::max(1, sc<int>(std::ceil(RECT.y + RECT.height)) - Y0);
                auto&     B = gl.backs[id];
                if (!B.tex || B.w != W || B.h != H) {
                    // glTexStorage неизменяем: под новый размер — новая текстура
                    if (B.tex)
                        glDeleteTextures(1, &B.tex);
                    glGenTextures(1, &B.tex);
                    if (!B.fbo)
                        glGenFramebuffers(1, &B.fbo);
                    g_pHyprOpenGL->setActiveTexture(GL_TEXTURE1);
                    glBindTexture(GL_TEXTURE_2D, B.tex);
                    const int LEVELS = 1 + sc<int>(std::floor(std::log2(std::max(W, H))));
                    glTexStorage2D(GL_TEXTURE_2D, LEVELS, GL_RGBA8, W, H);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    g_pHyprOpenGL->bindFramebuffer(GL_FRAMEBUFFER, B.fbo);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, B.tex, 0);
                    B.w = W;
                    B.h = H;
                }
                g_pHyprOpenGL->bindFramebuffer(GL_DRAW_FRAMEBUFFER, B.fbo);
                const bool INSIDE = X0 >= 0 && Y0 >= 0 && X0 + W <= FBSIZE.x && Y0 + H <= FBSIZE.y;
                if (!INSIDE) {
                    glClearColor(0, 0, 0, 0);
                    glClear(GL_COLOR_BUFFER_BIT);
                }
                const int SX0 = std::max(X0, 0), SY0 = std::max(Y0, 0);
                const int SX1 = std::min(X0 + W, sc<int>(FBSIZE.x)), SY1 = std::min(Y0 + H, sc<int>(FBSIZE.y));
                g_pHyprOpenGL->bindFramebuffer(GL_READ_FRAMEBUFFER, src->getFBID());
                if (SX1 > SX0 && SY1 > SY0)
                    glBlitFramebuffer(SX0, SY0, SX1, SY1, SX0 - X0, SY0 - Y0, SX1 - X0, SY1 - Y0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                g_pHyprOpenGL->setActiveTexture(GL_TEXTURE1);
                glBindTexture(GL_TEXTURE_2D, B.tex);
                glGenerateMipmap(GL_TEXTURE_2D);

                // Стекло — в рабочий буфер поверх фона, премультиплицированное.
                target->bind();
                g_pHyprOpenGL->blend(true);
                glUseProgram(gl.program);
                glUniform1i(gl.back, 1);
                glUniform1i(gl.around, 1);
                glUniform2f(gl.origin, sc<float>(X0), sc<float>(Y0));
                for (const auto& [name, v] : d.u)
                    setUniform(name, v);
                // Пиксели кадра Hyprland, а не Qt: пересчитываем то, что зависит от dpr.
                const float K = SCALE / d.dpr;
                float       unit = 1.F;
                for (const auto& [name, v] : d.u)
                    if (name == "uUnit" && !v.empty())
                        unit = v[0] * K;
                setUniform("uSize", {sc<float>(W), sc<float>(H)});
                setUniform("uUnit", {unit});
                setUniform("uDevicePx", {1.F / unit});
                setUniform("uAroundScale", {unit});
                for (const auto& [name, v] : d.u)
                    if (name == "uBlurShift" && !v.empty())
                        setUniform("uBlurShift", {v[0] + std::log2(K)});
                setUniform("qt_Opacity", {std::clamp(d.opacity, 0.F, 1.F)});

                glBindVertexArray(g_gl.vao);
                part.forEachRect([&ctx](const auto& R) {
                    g_pHyprOpenGL->scissor(ctx, &R, false);
                    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                });
                g_pHyprOpenGL->setCapStatus(GL_SCISSOR_TEST, false);
            }

            target->bind();
            g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
            glBindVertexArray(sc<GLuint>(prevVao));
            glUseProgram(sc<GLuint>(prevProgram));
            g_pHyprOpenGL->blend(BLENDBEFORE);
            return target;
        }
    }


    // ------------------------------------------------------------------ волна при уведомлении
    // Таймлайн и константы — как в ~/.config/quickshell/Gather.qml (glass-gather.ts).
    namespace Wave {
        constexpr float SPAN      = 420.F;
        constexpr float REACH     = SPAN * 1.15F;
        constexpr float T_IN      = 360.F;
        constexpr float T_RELEASE = 220.F;
        constexpr float T_RUN     = 1100.F;
        constexpr float T_RAMP    = 140.F;
        constexpr float T_RING_IN = 120.F;
        constexpr float PEEK      = 0.08F;
        constexpr float TIGHT     = 28.F;

        struct SState {
            bool                                                 running = false;
            PHLMONITORREF                                        monitor;
            Vector2D                                             at;            // логические px от левого верхнего угла монитора
            std::array<float, 4>                                 keep{};        // центр и полуразмер, логические px от угла монитора
            float                                                keepRadius = 0.F;
            float                                                t = 0.F, top0 = 1.F, gatherK = 0.F, front = 0.F, ring = 0.F;
            std::optional<std::chrono::steady_clock::time_point> last;
        };
        SState g;
        // Волна уже нарисована в этом кадре (перед первым слоем оболочки) и нужен ли следующий кадр.
        bool frameApplied = false, frameAgain = false;

        float  ease(float x) {
            return x * x * (3.F - 2.F * x);
        }
        float clamp01(float x) {
            return std::clamp(x, 0.F, 1.F);
        }

        // Как step(ms) в Gather.qml: false — волна кончилась.
        bool step(float ms) {
            g.t += ms;
            if (g.t < T_IN) {
                const float pull = g.t / T_IN;
                g.top0           = ease(pull) * pull;
                g.gatherK        = g.top0;
                g.front          = 0.F;
                g.ring           = 0.F;
                return true;
            }
            const float since = g.t - T_IN;
            const float k     = clamp01(since / T_RUN);
            if (k >= 1.F)
                return false;
            g.gatherK = g.top0 * std::pow(std::max(0.F, 1.F - since / T_RELEASE), 2.F);
            g.front   = (PEEK + (1.F - PEEK) * (1.F - std::pow(1.F - k, 2.4F))) * REACH;
            g.ring    = std::pow(1.F - k, 1.2F) * ease(clamp01(since / T_RAMP)) * ease(clamp01(since / T_RING_IN));
            return true;
        }

        enum eUniform : uint8_t {
            W_TEX = 0,
            W_FB_SIZE,
            W_SCALE,
            W_O,
            W_SPAN,
            W_REACH,
            W_USCALE,
            W_GATHER,
            W_HAZE,
            W_FRONT,
            W_WIDTH,
            W_RING,
            W_LEAN,
            W_WAVE,
            W_SPLIT,
            W_KEEP,
            W_KEEP_R,
            W_LAST,
        };
        constexpr const char* UNIFORM_NAMES[W_LAST] = {"tex",    "fbSize", "scale", "uO",    "uSpan", "uReach", "uScale", "uGather", "uHaze",
                                                       "uFront", "uWidth", "uRing", "uLean", "uWave", "uSplit", "uKeep",  "uKeepR"};

        struct {
            GLuint program = 0;
            GLint  loc[W_LAST]{};
            bool   failed = false;
        } gl;

        bool ensureProgram() {
            if (gl.program)
                return true;
            if (gl.failed)
                return false;
            const GLuint prog = linkProgram(LiquidGlass::Shaders::VERTEX, LiquidGlass::Shaders::WAVE_FRAGMENT);
            if (!prog || !ensureVao()) {
                if (prog)
                    glDeleteProgram(prog);
                gl.failed = true;
                return false;
            }
            for (int i = 0; i < W_LAST; ++i)
                gl.loc[i] = glGetUniformLocation(prog, UNIFORM_NAMES[i]);
            gl.program = prog;
            LOG(Log::INFO, "[liquid-glass] шейдер волны собран");
            return true;
        }

        void stop() {
            const auto MON = g.monitor.lock();
            g              = {};
            if (MON && g_pHyprRenderer)
                g_pHyprRenderer->damageMonitor(MON); // перерисовать кадр уже без волны
        }

        // Гнёт собранный кадр монитора: кадр -> рабочий буфер шейдером, затем обратно копией.
        // fb — какой буфер гнуть: кадр монитора или снятая копия фона (см. onFrameEnd).
        void draw(CRenderContext& ctx, const SP<IFramebuffer>& fb) {
            const auto MONITOR = ctx.m_data.pMonitor;
            const auto src     = dynamicPointerCast<CGLFramebuffer>(fb);
            if (!MONITOR || !src || !g_pHyprOpenGL || !g_pHyprRenderer)
                return;
            const auto target = dynamicPointerCast<CGLFramebuffer>(g_pHyprRenderer->getWorkBuffer(ctx));
            if (!target || target == src)
                return;
            const auto tex = src->getTexture();
            if (!tex || !ensureProgram())
                return;

            const auto  FB    = MONITOR->m_transformedSize;
            const float SCALE = std::max(sc<float>(MONITOR->m_scale), 0.1F);

            const bool  BLENDBEFORE = g_pHyprOpenGL->blendEnabled();
            GLint       prevProgram = 0, prevVao = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);

            target->bind();
            g_pHyprOpenGL->blend(false);
            g_pHyprOpenGL->setCapStatus(GL_STENCIL_TEST, false);
            g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
            tex->bind();
            tex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            tex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);

            glUseProgram(gl.program);
            const auto& L = gl.loc;
            glUniform1i(L[W_TEX], 0);
            glUniform2f(L[W_FB_SIZE], sc<float>(FB.x), sc<float>(FB.y));
            glUniform1f(L[W_SCALE], SCALE);
            glUniform2f(L[W_O], sc<float>(g.at.x), sc<float>(g.at.y));
            glUniform1f(L[W_SPAN], SPAN);
            glUniform1f(L[W_REACH], REACH);
            glUniform1f(L[W_USCALE], std::clamp(SPAN / 600.F, 0.25F, 1.F));
            glUniform1f(L[W_GATHER], g.gatherK);
            glUniform1f(L[W_HAZE], g.gatherK);
            glUniform1f(L[W_FRONT], g.front);
            glUniform1f(L[W_WIDTH], 0.5F * REACH / std::sqrt(TIGHT));
            glUniform1f(L[W_RING], g.ring);
            glUniform2f(L[W_LEAN], 0.16F, 0.45F);
            glUniform4f(L[W_WAVE], 16.F, 22.F, 8.F, 14.F);
            glUniform1f(L[W_SPLIT], 2.F);
            // keep (остров) больше не нужен: волна рисуется под слоями оболочки, и остров и так
            // поверх. Принимаем его ради совместимости, но не применяем: иначе под всем его
            // прямоугольником оставался прямой, неизогнутый фон.
            glUniform4f(L[W_KEEP], 0.F, 0.F, 0.F, 0.F);
            glUniform1f(L[W_KEEP_R], 0.F);

            glBindVertexArray(g_gl.vao);
            g_pHyprOpenGL->scissor(ctx, CBox{0, 0, FB.x, FB.y}, false);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

            // Обратно в кадр монитора: ножницы мешают копии, их выключаем.
            g_pHyprOpenGL->setCapStatus(GL_SCISSOR_TEST, false);
            g_pHyprOpenGL->bindFramebuffer(GL_READ_FRAMEBUFFER, target->getFBID());
            g_pHyprOpenGL->bindFramebuffer(GL_DRAW_FRAMEBUFFER, src->getFBID());
            glBlitFramebuffer(0, 0, sc<GLint>(FB.x), sc<GLint>(FB.y), 0, 0, sc<GLint>(FB.x), sc<GLint>(FB.y), GL_COLOR_BUFFER_BIT, GL_NEAREST);
            // Дальше рисует Hyprland: возвращаем его буфер кадра.
            if (const auto CUR = dynamicPointerCast<CGLFramebuffer>(ctx.m_data.currentFB))
                CUR->bind();
            else
                src->bind();

            glBindVertexArray(sc<GLuint>(prevVao));
            glUseProgram(sc<GLuint>(prevProgram));
            g_pHyprOpenGL->blend(BLENDBEFORE);
        }

        // Кадр монитора собран: продвинуть волну и нарисовать её. true — нужен следующий кадр.
        // Кадр, в котором волна рисуется: обычный кадр своего монитора.
        bool frameOk(CRenderContext& ctx) {
            const auto MON = g.monitor.lock();
            return MON && ctx.m_data.pMonitor == MON && ctx.m_mode == RENDER_MODE_NORMAL && !ctx.readOnlyEffects() && !ctx.m_gl.fakeFrame &&
                ctx.m_gl.offloadedFramebuffer;
        }

        // mid — волна рисуется посреди кадра, перед слоями оболочки. Тогда гнём и копии фона,
        // которые Hyprland уже снял для слоёв с размытием (ctx.m_backdropCaptures): размытие и
        // стекло слоя берут фон из такой копии, а не из кадра, и под слоем остался бы прямой фон.
        bool onFrameEnd(CRenderContext& ctx, bool mid = false) {
            const auto MON = g.monitor.lock();
            if (!MON) {
                g = {};
                return false;
            }
            static const bool DEBUG = getenv("LIQUID_GLASS_DEBUG");
            if (DEBUG)
                std::fprintf(stderr, "[liquid-glass] wave frame: same=%d mode=%d ro=%d fake=%d off=%d t=%.0f\n", ctx.m_data.pMonitor == MON, sc<int>(ctx.m_mode),
                             ctx.readOnlyEffects(), ctx.m_gl.fakeFrame, ctx.m_gl.offloadedFramebuffer, g.t);
            if (!frameOk(ctx))
                return false;

            const auto now = std::chrono::steady_clock::now();
            float      ms  = 0.F;
            if (g.last)
                ms = std::min(std::chrono::duration<float, std::milli>(now - *g.last).count(), 1000.F / 30.F);
            g.last = now;

            if (!step(ms)) {
                stop();
                return false;
            }
            draw(ctx, ctx.m_data.currentFB);
            if (mid)
                for (const auto& cap : ctx.m_backdropCaptures)
                    if (cap.framebuffer && cap.framebuffer != ctx.m_data.currentFB && cap.framebuffer->getTexture())
                        draw(ctx, cap.framebuffer);
            return true;
        }

        // Запуск. Координаты логические, как у окон Hyprland; монитор — тот, на котором точка.
        std::string start(const Vector2D& at, std::optional<CBox> keep, float keepRadius) {
            if (!State::monitorState())
                return "нет мониторов";
            const auto MON = State::monitorState()->query().vec(at).run();
            if (!MON || !MON->logicalBox().containsPoint(at))
                return "точка вне мониторов";
            if (Fullscreen::controller() && Fullscreen::controller()->hasFullscreen(MON))
                return "на мониторе полноэкранное окно";

            const auto OLD = g.monitor.lock();
            g              = {};
            g.running      = true;
            g.monitor      = MON;
            g.at           = at - MON->m_position;
            if (keep && keep->width > 0 && keep->height > 0) {
                const auto local = keep->copy().translate(-MON->m_position);
                g.keep           = {sc<float>(local.x + local.width / 2), sc<float>(local.y + local.height / 2), sc<float>(local.width / 2), sc<float>(local.height / 2)};
                g.keepRadius     = std::min({keepRadius, sc<float>(local.width / 2), sc<float>(local.height / 2)});
            }
            if (OLD && OLD != MON)
                g_pHyprRenderer->damageMonitor(OLD);
            g_pHyprRenderer->damageMonitor(MON);
            return "";
        }
    }

    void destroyWaveProgram() {
        if (Wave::gl.program)
            glDeleteProgram(Wave::gl.program);
        Wave::gl.program = 0;
    }

    // hl.plugin.liquid_glass.wave({ x = 960, y = 120, keep = { x, y, w, h }, keep_radius = 20 })
    // keep можно и полями: { x = …, y = …, w = …, h = … }. Возвращает true, если волна пошла,
    // иначе false и причину.
    double luaNumField(lua_State* L, int table, const char* name, int index, bool* ok) {
        lua_getfield(L, table, name);
        if (lua_isnil(L, -1) && index > 0) {
            lua_pop(L, 1);
            lua_rawgeti(L, table, index);
        }
        int        isnum = 0;
        const auto v     = lua_tonumberx(L, -1, &isnum);
        lua_pop(L, 1);
        if (!isnum && ok)
            *ok = false;
        return isnum ? v : 0.0;
    }

    int luaWave(lua_State* L) {
        auto fail = [L](const std::string& why) {
            lua_pushboolean(L, 0);
            lua_pushstring(L, why.c_str());
            return 2;
        };
        if (!lua_istable(L, 1))
            return luaL_error(L, "hl.plugin.liquid_glass.wave: нужна таблица { x = …, y = …, keep = { x, y, w, h }, keep_radius = … }");

        bool       ok = true;
        const auto X  = luaNumField(L, 1, "x", 0, &ok);
        const auto Y  = luaNumField(L, 1, "y", 0, &ok);
        if (!ok)
            return luaL_error(L, "hl.plugin.liquid_glass.wave: x и y — числа (логические px)");

        std::optional<CBox> keep;
        lua_getfield(L, 1, "keep");
        if (lua_istable(L, -1)) {
            const int T   = lua_gettop(L);
            bool      kok = true;
            CBox      box{luaNumField(L, T, "x", 1, &kok), luaNumField(L, T, "y", 2, &kok), luaNumField(L, T, "w", 3, &kok), luaNumField(L, T, "h", 4, &kok)};
            if (!kok) {
                lua_pop(L, 1);
                return luaL_error(L, "hl.plugin.liquid_glass.wave: keep — { x, y, w, h } числами");
            }
            keep = box;
        }
        lua_pop(L, 1);
        bool       rok    = true;
        const auto RADIUS = sc<float>(luaNumField(L, 1, "keep_radius", 0, &rok));

        if (!g_cfg.waveEnabled || !g_cfg.waveEnabled->value())
            return fail("волна выключена (plugin.liquid_glass.wave_enabled)");

        const auto ERR = Wave::start({X, Y}, keep, rok ? std::max(RADIUS, 0.F) : 0.F);
        if (!ERR.empty())
            return fail(ERR);
        lua_pushboolean(L, 1);
        return 1;
    }

    // ------------------------------------------------------------------ перехваты
    using blurFramebuffer_t              = SP<IFramebuffer> (*)(CHyprGLRenderer*, CRenderContext&, SP<IFramebuffer>, float, const CRegion&, const SBlurContext&);
    using expandBlurDamage_t             = void (*)(const CHyprGLRenderer*, CRegion&, float);
    using blurProviderRequiresLiveBlur_t = bool (*)(const CHyprGLRenderer*);

    CFunctionHook* g_hookBlur   = nullptr;
    CFunctionHook* g_hookExpand = nullptr;
    CFunctionHook* g_hookLive   = nullptr;
    CFunctionHook* g_hookEnd    = nullptr;
    CFunctionHook* g_hookDrawTex = nullptr;

    // Элемент, который сейчас рисует IElementRenderer::drawTex (внутри него зовётся размытие).
    CTexPassElement* g_curTex = nullptr;

    using drawTex_t = void (*)(IElementRenderer*, CRenderContext&, WP<CTexPassElement>, const CRegion&);

    void hkDrawTex(IElementRenderer* thisptr, CRenderContext& ctx, WP<CTexPassElement> element, const CRegion& damage) {
        // Волна гнёт только то, что под оболочкой: рисуем её перед первым слоем top/overlay
        // с namespace quickshell*, тогда сами слои (и их стекло, которое берёт фон из кадра)
        // ложатся поверх уже изогнутого кадра. Нет таких слоёв — волна рисуется в end().
        if (Wave::g.running && !Wave::frameApplied && element) {
            const auto LS = element->m_data.currentLS.lock();
            if (LS && LS->m_layer >= 2 && LS->m_namespace.starts_with("quickshell") && Wave::frameOk(ctx)) {
                Wave::frameApplied = true;
                Wave::frameAgain   = Wave::onFrameEnd(ctx, true);
                if (Exact::trace()) {
                    const auto E = ctx.m_data.damage.getExtents();
                    const auto F = ctx.m_data.finalDamage.getExtents();
                    std::fprintf(stderr, "[lg-trace] %.3f wave mid ns=%s captures=%zu dmg=%.0f,%.0f %.0fx%.0f final=%.0f,%.0f %.0fx%.0f\n", Exact::nowMs(),
                                 LS->m_namespace.c_str(), ctx.m_backdropCaptures.size(), E.x, E.y, E.width, E.height, F.x, F.y, F.width, F.height);
                }
            }
        }
        auto* const PREV = g_curTex;
        g_curTex         = element.get();
        rc<drawTex_t>(g_hookDrawTex->m_original)(thisptr, ctx, element, damage);
        g_curTex = PREV;
    }

    using end_t = void (*)(CHyprOpenGLImpl*, CRenderContext&);

    // Конец кадра монитора: тут, до копии на выход, гнём кадр волной. Без волны — только вызов оригинала.
    void hkEnd(CHyprOpenGLImpl* thisptr, CRenderContext& ctx) {
        bool AGAIN = false;
        if (Wave::g.running) {
            if (!Wave::frameApplied)
                Wave::frameAgain = Wave::onFrameEnd(ctx);
            AGAIN = Wave::frameAgain && Wave::g.running;
        }
        if (Wave::g.running && Exact::trace()) {
            const auto E = ctx.m_data.damage.getExtents();
            const auto F = ctx.m_data.finalDamage.getExtents();
            std::fprintf(stderr, "[lg-trace] %.3f wave end mid=%d again=%d ok=%d dmg=%.0f,%.0f %.0fx%.0f final=%.0f,%.0f %.0fx%.0f\n", Exact::nowMs(), Wave::frameApplied, AGAIN,
                         Wave::frameOk(ctx), E.x, E.y, E.width, E.height, F.x, F.y, F.width, F.height);
        }
        Wave::frameApplied = false;
        Wave::frameAgain   = false;
        rc<end_t>(g_hookEnd->m_original)(thisptr, ctx);
        if (AGAIN) {
            if (const auto MON = Wave::g.monitor.lock())
                g_pHyprRenderer->damageMonitor(MON); // следующий кадр — снова целиком
        }
    }

    using layerCommit_t = void (*)(Desktop::View::CLayerSurface*);
    CFunctionHook* g_hookCommit = nullptr;

    // Слой закоммитил кадр: с ним — ждущие описания стекла этого слоя (см. Exact::queue).
    void hkLayerCommit(Desktop::View::CLayerSurface* thisptr) {
        rc<layerCommit_t>(g_hookCommit->m_original)(thisptr);
        if (thisptr && (!Exact::g_pending.empty() || Exact::trace()))
            Exact::onLayerCommit(thisptr->m_namespace);
    }

    SP<IFramebuffer> hkBlurFramebuffer(CHyprGLRenderer* thisptr, CRenderContext& ctx, SP<IFramebuffer> source, float strength, const CRegion& damage,
                                       const SBlurContext& context) {
        const auto ORIGINAL = rc<blurFramebuffer_t>(g_hookBlur->m_original);

        static const bool DEBUG = getenv("LIQUID_GLASS_DEBUG");
        if (DEBUG) {
            static int n = 0;
            if (n++ < 40)
                std::fprintf(stderr, "[liquid-glass] blur: shape=%d owner=%d box=%.0f,%.0f %.0fx%.0f r=%.1f damage=%d strength=%.2f\n", context.shape.has_value(),
                             !context.owner.expired(), context.shape ? context.shape->box.x : 0., context.shape ? context.shape->box.y : 0.,
                             context.shape ? context.shape->box.width : 0., context.shape ? context.shape->box.height : 0., context.shape ? context.shape->radius : 0.F,
                             sc<int>(damage.getRects().size()), strength);
        }

        // Слой оболочки с подходящим namespace: стекло по альфе слоя.
        if (enabled() && g_curTex && context.shape && context.shape->box.width >= 2 && context.shape->box.height >= 2 && ctx.m_data.pMonitor && !damage.empty()) {
            const auto& D  = g_curTex->m_data;
            const auto  LS = D.currentLS.lock();
            // Оболочка прислала описания стёкол этого слоя: рисуем их шейдером оболочки.
            if (LS && !Exact::gl.failed && (Exact::hasFor(LS->m_namespace, ctx.m_data.pMonitor->m_name) || (Exact::g_active && layerMatches(LS->m_namespace)))) {
                const auto OUT = Exact::draw(ctx, source, damage, context.shape->box, LS->m_namespace);
                if (OUT)
                    return OUT;
            }
            if (LS && D.tex && D.tex->m_type != TEXTURE_EXTERNAL && D.tex->m_type != TEXTURE_INVALID && !g_layerGl.failed && layerMatches(LS->m_namespace)) {
                const auto P   = layerParams(LS->m_namespace);
                const auto OUT = drawLayerGlass(ctx, source, damage, context.shape->box, D.tex, P);
                if (OUT)
                    return OUT;
            }
        }

        const bool USE = enabled() && !g_gl.failed && context.shape && context.shape->box.width >= 2 && context.shape->box.height >= 2 && ctx.m_data.pMonitor &&
            (!g_cfg.windowsOnly || !g_cfg.windowsOnly->value() || !context.owner.expired());
        if (!USE || damage.empty())
            return ORIGINAL(thisptr, ctx, source, strength, damage, context);

        // Размываем с запасом: шейдер берёт фон со сдвигом внутрь окна до maxShift.
        const float SCALE  = std::max(sc<float>(ctx.m_data.pMonitor->m_scale), 0.1F);
        const auto  MARGIN = sc<int>(std::ceil(maxShiftLogical() * SCALE)) + 2;
        CRegion     wide{damage};
        wide.expand(MARGIN);
        wide.intersect(CBox{0, 0, ctx.m_data.pMonitor->m_transformedSize.x, ctx.m_data.pMonitor->m_transformedSize.y});

        const auto blurred = ORIGINAL(thisptr, ctx, source, strength, wide, context);
        if (!blurred)
            return blurred;

        return drawGlass(ctx, source, blurred, damage, *context.shape);
    }

    void hkExpandBlurDamage(const CHyprGLRenderer* thisptr, CRegion& damage, float multiplier) {
        rc<expandBlurDamage_t>(g_hookExpand->m_original)(thisptr, damage, multiplier);
        if (enabled()) { // масштаб монитора здесь неизвестен: берём с запасом на 2x
            // Линза слоя зависит от маски на расстоянии bevel: изменение альфы сдвигает край.
            const auto  P     = layerParams("");
            const float LAYER = g_cfg.layerGlass && g_cfg.layerGlass->value() && !Exact::g_active ? layerMaxShift(P) : 0.F;
            damage.expand(std::ceil(std::max(maxShiftLogical(), LAYER) * 2.F * multiplier));
            // Точное стекло берёт фон со всей своей площади: задело — перерисовать целиком.
            // Монитор здесь неизвестен: прямоугольник другого монитора лишь добавит работы.
            for (const auto& [id, d] : Exact::g_descs)
                if (!d.onMonitor.empty() && !damage.copy().intersect(d.onMonitor).empty())
                    damage.add(d.onMonitor);
        }
    }

    bool hkBlurProviderRequiresLiveBlur(const CHyprGLRenderer* thisptr) {
        if (enabled() && !g_gl.failed)
            return true;
        return rc<blurProviderRequiresLiveBlur_t>(g_hookLive->m_original)(thisptr);
    }

    // Ищем по точному искажённому (mangled) имени и сравниваем signature целиком.
    // По SFunctionMatch::demangled сверять нельзя: в Hyprland 0.57 findFunctionsByName
    // не увеличивает номер строки, если dlsym не нашёл символ, и расшифрованные имена
    // съезжают относительно адресов. С фильтром по demangled на имя "end" перехват
    // вставал на CHyprOpenGLImpl::scissor и ронял Hyprland.
    // Имена ниже — из `nm -D /usr/bin/Hyprland`; после обновления Hyprland проверить.
    CFunctionHook* hookOne(const std::string& mangled, void* dest) {
        for (const auto& m : HyprlandAPI::findFunctionsByName(g_handle, mangled)) {
            if (m.signature != mangled || !m.address)
                continue;
            auto* hook = HyprlandAPI::createFunctionHook(g_handle, m.address, dest);
            if (hook && hook->hook())
                return hook;
            if (hook)
                HyprlandAPI::removeFunctionHook(g_handle, hook);
            break;
        }
        return nullptr;
    }

    void fail(const std::string& why) {
        HyprlandAPI::addNotification(g_handle, "[liquid-glass] " + why, CHyprColor{1.0, 0.3, 0.3, 1.0}, 8000);
        throw std::runtime_error("[liquid-glass] " + why);
    }
}

namespace {
    SP<IPC::Socket1::SCommand> g_exactCmd;
}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    g_handle = handle;

    // Плагин собран под конкретный Hyprland: с другой сборкой не грузимся.
    const std::string HASH        = __hyprland_api_get_hash();
    const std::string CLIENT_HASH = __hyprland_api_get_client_hash();
    if (HASH != CLIENT_HASH)
        fail("собран под другую версию Hyprland, пересоберите (make)");

    // Настройки регистрируем до перехватов: перехваты их читают.
    g_cfg.enabled     = makeShared<Config::Values::CBoolValue>("plugin:liquid_glass:enabled", "жидкое стекло под окнами вместо обычного размытия", true);
    g_cfg.windowsOnly = makeShared<Config::Values::CBoolValue>("plugin:liquid_glass:windows_only", "только окна; слои (панели, меню оболочки) — обычное размытие", true);
    g_cfg.flipY       = makeShared<Config::Values::CBoolValue>("plugin:liquid_glass:flip_y", "перевернуть ось y (если блики оказались снизу)", false);
    HyprlandAPI::addConfigValueV2(handle, g_cfg.enabled);
    HyprlandAPI::addConfigValueV2(handle, g_cfg.windowsOnly);
    HyprlandAPI::addConfigValueV2(handle, g_cfg.flipY);
    g_cfg.waveEnabled = makeShared<Config::Values::CBoolValue>("plugin:liquid_glass:wave_enabled", "волна по экрану по hl.plugin.liquid_glass.wave()", true);
    HyprlandAPI::addConfigValueV2(handle, g_cfg.waveEnabled);
    for (const auto& o : FLOAT_OPTS) {
        auto v = makeShared<Config::Values::CFloatValue>(o.name, o.description, o.def, Config::Values::SFloatValueOptions{.min = o.min, .max = o.max});
        HyprlandAPI::addConfigValueV2(handle, v);
        g_cfg.floats.emplace_back(std::move(v));
    }
    g_cfg.layerGlass = makeShared<Config::Values::CBoolValue>("plugin:liquid_glass:layer_glass", "стекло по альфе под слоями с namespace по layer_namespace", true);
    HyprlandAPI::addConfigValueV2(handle, g_cfg.layerGlass);
    g_cfg.layerNamespace =
        makeShared<Config::Values::CStringValue>("plugin:liquid_glass:layer_namespace", "регулярное выражение namespace слоёв со стеклом по альфе (совпадение со всей строкой)", Config::STRING{"quickshell-glass.*"});
    HyprlandAPI::addConfigValueV2(handle, g_cfg.layerNamespace);
    for (const auto& o : LAYER_OPTS) {
        auto v = makeShared<Config::Values::CFloatValue>(o.name, o.description, o.def, Config::Values::SFloatValueOptions{.min = o.min, .max = o.max});
        HyprlandAPI::addConfigValueV2(handle, v);
        g_cfg.layerFloats.emplace_back(std::move(v));
    }

    // Render::GL::CHyprGLRenderer::blurFramebuffer(CRenderContext&, SP<IFramebuffer>, float, const CRegion&, const SBlurContext&)
    g_hookBlur = hookOne("_ZN6Render2GL15CHyprGLRenderer15blurFramebufferERNS_14CRenderContextEN9Hyprutils6Memory14CSharedPointerINS_12IFramebufferEEEfRKNS4_4Math7CRegionERKNS_12SBlurContextE",
                         rc<void*>(&hkBlurFramebuffer));
    // Render::GL::CHyprGLRenderer::expandBlurDamage(CRegion&, float) const
    g_hookExpand = hookOne("_ZNK6Render2GL15CHyprGLRenderer16expandBlurDamageERN9Hyprutils4Math7CRegionEf", rc<void*>(&hkExpandBlurDamage));
    // Render::GL::CHyprGLRenderer::blurProviderRequiresLiveBlur() const
    g_hookLive = hookOne("_ZNK6Render2GL15CHyprGLRenderer28blurProviderRequiresLiveBlurEv", rc<void*>(&hkBlurProviderRequiresLiveBlur));

    // Render::GL::CHyprOpenGLImpl::end(CRenderContext&)
    g_hookEnd = hookOne("_ZN6Render2GL15CHyprOpenGLImpl3endERNS_14CRenderContextE", rc<void*>(&hkEnd));
    // Render::IElementRenderer::drawTex(CRenderContext&, WP<CTexPassElement>, const CRegion&)
    g_hookDrawTex = hookOne("_ZN6Render16IElementRenderer7drawTexERNS_14CRenderContextEN9Hyprutils6Memory12CWeakPointerI15CTexPassElementEERKNS3_4Math7CRegionE",
                            rc<void*>(&hkDrawTex));

    if (!g_hookBlur || !g_hookExpand || !g_hookLive || !g_hookEnd || !g_hookDrawTex) {
        for (auto* h : {g_hookBlur, g_hookExpand, g_hookLive, g_hookEnd, g_hookDrawTex})
            if (h)
                HyprlandAPI::removeFunctionHook(handle, h);
        g_hookBlur = g_hookExpand = g_hookLive = g_hookEnd = g_hookDrawTex = nullptr;
        fail("не нашлись функции размытия Hyprland, плагин не включён");
    }

    // Описания стёкол от оболочки: `liquidglass` + строки set/del/reset (см. Exact).
    g_exactCmd = HyprlandAPI::registerHyprCtlCommand(handle, IPC::Socket1::SCommand{.name = "liquidglass", .match = IPC::Socket1::COMMAND_MATCH_PREFIX, .handler = Exact::onCommand});
    if (!g_exactCmd)
        HyprlandAPI::addNotification(handle, "[liquid-glass] не удалось добавить команду liquidglass", CHyprColor{1.0, 0.6, 0.2, 1.0}, 6000);

    // Desktop::View::CLayerSurface::onCommit() — описания стекла применяются вместе с кадром слоя.
    // Не нашлась — описания применяются сразу по приходу (как без синхронизации).
    g_hookCommit = hookOne("_ZN7Desktop4View13CLayerSurface8onCommitEv", rc<void*>(&hkLayerCommit));
    if (g_hookCommit && g_pCompositor && g_pCompositor->m_wlEventLoop)
        Exact::g_pendingTimer = wl_event_loop_add_timer(g_pCompositor->m_wlEventLoop, Exact::onPendingTimer, nullptr);
    Exact::Stream::start();

    if (!HyprlandAPI::addLuaFunction(handle, "liquid_glass", "wave", luaWave))
        HyprlandAPI::addNotification(handle, "[liquid-glass] не удалось добавить hl.plugin.liquid_glass.wave", CHyprColor{1.0, 0.6, 0.2, 1.0}, 6000);

    LOG(Log::INFO, "[liquid-glass] загружен");
    return {"liquid-glass", "Liquid glass instead of blur under translucent windows and shell layers", "nevernight1337-dev", "0.1.0"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    if (Wave::g.running)
        Wave::stop();
    // Перехваты Hyprland снимет сам после выхода; программу GL удаляем здесь.
    Exact::Stream::stop();
    if (Exact::g_pendingTimer)
        wl_event_source_remove(Exact::g_pendingTimer);
    Exact::g_pendingTimer = nullptr;
    Exact::g_pending.clear();
    if (g_exactCmd)
        HyprlandAPI::unregisterHyprCtlCommand(g_handle, g_exactCmd);
    g_exactCmd = nullptr;
    destroyProgram();
    Exact::g_descs.clear();
    g_cfg = {};
}
