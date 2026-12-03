#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include <libplacebo/shaders/custom.h>
#include <microsoft_directshow/MadVRShaderLoader.h>
#include <VP-V/modules/output/dither/CustomHookParameters.h>

// Custom GLSL hooks for the VP Renderer: [shader.standard.*] rules with a
// glsl_file. NLS keeps its own geometry-coupled lifecycle in the renderer; this
// chain owns every other selected hook. Entries load lazily on the render
// thread, reload when a template value they use changes, and drop out (one log
// line) on read, template, parse or runtime failure so rendering continues
// with libplacebo's configured dither.
namespace CustomHookChain
{
    // Built-in {{name}} templates available to every custom GLSL rule.
    struct TemplateValues
    {
        int outputWidth = 0;
        int outputHeight = 0;
        int sourceWidth = 0;
        int sourceHeight = 0;
        double refreshHz = 0.0;
        double sourceFps = 0.0;
        // Modularity 2026-10-25 (efficiency audit #8a): {{output_width_q4}} / {{output_width_b16}}
        // (and heights) are the sigma-delta's quarter / block grids only with efficiency_fixes
        // on; off (the default, the Original pathway) they are the full output size as before.
        bool sigmaDeltaGrids = false;

        bool operator==(const TemplateValues& other) const
        {
            return outputWidth == other.outputWidth && outputHeight == other.outputHeight &&
                sourceWidth == other.sourceWidth && sourceHeight == other.sourceHeight &&
                refreshHz == other.refreshHz && sourceFps == other.sourceFps &&
                sigmaDeltaGrids == other.sigmaDeltaGrids;
        }
        bool operator!=(const TemplateValues& other) const { return !(*this == other); }
    };

    struct VpvConfiguredShaderRule : public ConfiguredShaderRule
    {
        bool cinemaOnly = false;
        VpvConfiguredShaderRule() = default;
        explicit VpvConfiguredShaderRule(const ConfiguredShaderRule& base) : ConfiguredShaderRule(base) {}
    };

    // Rules this chain owns, in execution order. Like the madVR path, the
    // profile list order leads and the per-rule stage order breaks ties.
    std::vector<ConfiguredShaderRule> SelectRules(
        const std::vector<ConfiguredShaderRule>& selection);
    std::vector<VpvConfiguredShaderRule> SelectVpvRules(
        const std::vector<VpvConfiguredShaderRule>& selection);

    // Replaces {{name}} with built-ins first, then rule parameters. Fails when a
    // {{identifier}} token remains or a used built-in is not yet known (zero).
    // Efficiency audit 2026-10-24 #8a: ceil((n + 1.5) / 4) and ceil((n + 7.5) / 16) in integers.
    inline int QuarterGrid(int n) { return n > 0 ? (2 * n + 10) / 8 : 0; }
    inline int BlockGrid(int n) { return n > 0 ? (2 * n + 46) / 32 : 0; }

    // W2-C8: `// VP_INCLUDE <id>` lines are expanded right after a rule's file is read (Ensure), before the
    // quantiser / prescaler checks, templates and parsing: ExpandVpIncludes, VpShaderInclude.h.

    bool ApplyTemplates(std::string& source, const TemplateValues& values,
        const std::map<std::string, std::string>& parameters, std::string& reason);

    // Identifies the built-in template values a shader source depends on, so
    // unrelated changes (for example source size for an OUTPUT hook) never
    // rebuild it and discard its storage textures.
    std::string TemplateKey(const std::string& source, const TemplateValues& values);

    // ApplyHookParameters, SetHookParameter and HooksOutput (//!PARAM access on a parsed hook) are in the MFC-free
    // CustomHookParameters.h, included above (GRANT #11b: DitherNeedGpu.h's HookGuard uses them without this header).

    // Audit 2026-10-16: a hook that quantises the output itself (replaces
    // libplacebo's dither). Only such a hook suppresses the dither; any other
    // OUTPUT-stage hook keeps it. Marked by this token anywhere in the shader
    // source (a plain comment line, never a //! directive, which libplacebo
    // would reject), or by the sigma-delta's file name for older copies.
    constexpr const char* OutputQuantizerMarker = "VP_OUTPUT_QUANTIZER";
    constexpr const char* SigmaDeltaFileName = "Temporal sigma-delta.glsl";
    bool IsOutputQuantizer(const std::string& filename, const std::string& source);

    // Stage 8b one-axis (N9-P12): a LUMA prescaler (a CNN doubler such as FSRCNNX / ArtCNN),
    // recognised by its source, not its file name: a pass that hooks LUMA and declares
    // //!WIDTH or //!HEIGHT as "LUMA.w <k> *" / "LUMA.h <k> *" (or HOOKED.w / HOOKED.h) with k > 1.
    bool IsLumaPrescaler(const std::string& source);

    struct Loader
    {
        std::function<bool(const std::string& filename, std::string& source,
            std::string& reason)> read;
        std::function<const pl_hook*(const std::string& source)> parse;
        std::function<void(const pl_hook*& hook)> destroy;
    };

    class Chain
    {
    public:
        explicit Chain(Loader loader);
        ~Chain();
        Chain(const Chain&) = delete;
        Chain& operator=(const Chain&) = delete;

        // Replaces the configured rules and destroys every loaded hook. Returns
        // the signatures of hooks libplacebo had disabled at runtime so the
        // renderer can clear its own record of them.
        std::vector<uint64_t> Configure(const std::vector<ConfiguredShaderRule>& selection);
        std::vector<uint64_t> Configure(const std::vector<VpvConfiguredShaderRule>& selection);
        void Clear();

        // Loads entries that are new or whose template key changed. Returns
        // true when the set of loaded hooks changed.
        bool Ensure(const TemplateValues& values);

        // Hooks to submit this frame. cinema_only entries are skipped when
        // lowLatency is true.
        void Collect(bool lowLatency, std::vector<const pl_hook*>& hooks) const;
        // Count of hooks that Collect(lowLatency, ...) would submit, without pushing or allocating.
        size_t SubmittedCount(bool lowLatency) const;

        // True when a hook submitted this frame quantises the OUTPUT stage
        // (IsOutputQuantizer, audit 2026-10-16); the renderer then clears
        // libplacebo's dither for that frame. Other OUTPUT hooks keep it.
        bool SuppressesDither(bool lowLatency) const;

        // Audit 2026-10-16: true when `hook` is a loaded output quantiser of
        // this chain, so the renderer can confirm one is still in the frame's
        // hook list (it drops the sigma-delta on an unsupported code domain).
        bool IsQuantizerHook(const pl_hook* hook) const;

        // W2-C8: the current value of a //!PARAM of the loaded output quantiser (the sigma-delta), as the hook holds it
        // (the rule's parameter or the shader's default). False when no quantiser is loaded or it has no such parameter.
        bool QuantizerParameter(const char* name, double& value) const;
        // The CONFIGURED value of that parameter: the rule's (incl. the VP rule defaults below) or the shader's declared
        // initial value - never a per-frame override. False when no quantiser is loaded or it has no such parameter.
        bool QuantizerConfigured(const char* name, double& value) const;
        // Sets that parameter on the loaded quantiser for the following renders (a per-frame override; clamped to range).
        bool SetQuantizerParameter(const char* name, double value) const;
        // Owner 2026-11-11 22:39 (doc 91:108): the sigma-delta rule's motion compensation defaults ON. A rule that sets
        // param_motion_compensation keeps its value; applied to a quantiser that declares the parameter.
        static const char* SigmaDeltaCompensationDefault() { return "1"; }

        // Stage 8b one-axis: true when `hook` is a loaded LUMA prescaler of this chain
        // (IsLumaPrescaler); the scaling stage drops it from a one-axis upscale's hook list.
        bool IsPrescalerHook(const pl_hook* hook) const;

        // Latches entries whose hook libplacebo disabled at runtime. Returns
        // true when at least one entry newly dropped out.
        bool MarkRuntimeFailures(const uint64_t* signatures, int count);
        // The configured output quantiser (the sigma-delta) that does not run (silent-fallbacks
        // batch): "" when none failed, kQuantizerNotLoaded or kQuantizerDisabled.
        static constexpr const char* kQuantizerNotLoaded = "not loaded";
        static constexpr const char* kQuantizerDisabled = "disabled";
        std::string QuantizerProblem() const;
        // Rule names (the file name when a rule has no name) of non-quantiser entries that
        // did not load or were disabled at runtime, in entry order (no silent fallbacks).
        std::vector<std::string> LoadFailures() const;

        // True when a submitted rule loads this file (by name, any folder,
        // case-insensitive). Stage 8 needs the SSIM downscaler in the chain.
        bool SubmitsFile(const std::string& fileName, bool lowLatency) const;

        // One description per submitted hook, for the stats overlay.
        std::vector<std::string> ActiveDescriptions(bool lowLatency) const;

        size_t ConfiguredCount() const { return entries.size(); }

    private:
        struct Entry
        {
            VpvConfiguredShaderRule rule;
            bool sourceRead = false;
            std::string source;
            std::string key;
            const pl_hook* hook = nullptr;
            bool quantizer = false;   // IsOutputQuantizer (audit 2026-10-16)
            bool prescaler = false;   // IsLumaPrescaler (Stage 8b one-axis)
            bool loadFailed = false;
            bool runtimeFailed = false;
            unsigned usedBuiltIns = 0;   // bit i set: source contains built-in i's {{token}}
            bool evaluated = false;      // key check reached for the current source
            bool pending = false;        // a used built-in is not known yet: retry next frame
        };

        bool Submitted(const Entry& entry, bool lowLatency) const;
        void DestroyHook(Entry& entry);

        Loader loader;
        std::vector<Entry> entries;
        // Fast exit for Ensure: the values of the last call and whether every entry settled.
        TemplateValues lastValues;
        bool settled = false;
    };
}

namespace CustomHookChain
{
    // W2-C8 (C8-FINDING): true when the loaded quantiser's CONFIGURED parameter is on (>= 0.5): the sigma-delta asks the
    // vector engine for vectors only when its motion compensation can use them.
    inline bool QuantizerOn(const Chain& chain, const char* name)
    {
        double value = 0.0;
        return chain.QuantizerConfigured(name, value) && value >= 0.5;
    }
}
