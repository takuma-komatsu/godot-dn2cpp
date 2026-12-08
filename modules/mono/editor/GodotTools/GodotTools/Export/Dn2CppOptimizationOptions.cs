using System;
using System.Collections.Generic;

namespace GodotTools.Export
{
    internal sealed class Dn2CppOptimizationOptions
    {
        private readonly string? _reflectionTrimmingArgument;
        private readonly bool _trimGodotClasses;
        private readonly bool _sharedGenerics;
        private readonly bool _compressMetadata;
        private readonly string _strippingLevel;
        private readonly string _wasmOptimizationLevel;

        public Dn2CppOptimizationOptions(Func<string, bool?> getOption, long strippingLevel = 0,
            long wasmOptimizationLevel = 2, long reflectionTrimming = 0)
        {
            // Existing presets lack these keys and must inherit the export defaults.
            _trimGodotClasses = getOption("trim_godot_classes") ?? true;
            _sharedGenerics = getOption("shared_generics") ?? true;
            _compressMetadata = getOption("compress_metadata") ?? true;
            _strippingLevel = strippingLevel switch
            {
                0 => "high",
                1 => "medium",
                2 => "low",
                _ => throw new InvalidOperationException("dn2cpp: Stripping Level must be High, Medium or Low."),
            };
            _reflectionTrimmingArgument = reflectionTrimming switch
            {
                // High and Medium follow the CLI; Godot Low also trims reflection by default.
                0 => _strippingLevel == "low" ? "--trim-reflection" : null,
                1 => "--trim-reflection",
                2 => "--no-trim-reflection",
                _ => throw new InvalidOperationException("dn2cpp: Reflection Trimming must be Use Stripping Level, On or Off."),
            };
            _wasmOptimizationLevel = wasmOptimizationLevel switch
            {
                1 => "1",
                2 => "2",
                3 => "3",
                _ => throw new InvalidOperationException("dn2cpp: Wasm Optimization Level must be O1, O2 or O3."),
            };
        }

        public void AppendArguments(List<string> arguments)
        {
            arguments.Add("--stripping-level");
            arguments.Add(_strippingLevel);
            if (_reflectionTrimmingArgument is not null)
                arguments.Add(_reflectionTrimmingArgument);
            if (_trimGodotClasses)
                arguments.Add("--trim-godot-classes");
            if (!_sharedGenerics)
                arguments.Add("--no-shared-generics");
            if (!_compressMetadata)
                arguments.Add("--no-metadata-compression");
        }

        public void AppendExtraArguments(List<string> arguments, string[] extraArguments)
        {
            for (int i = 0; i < extraArguments.Length; i++)
            {
                if (extraArguments[i] != "--stripping-level")
                {
                    arguments.Add(extraArguments[i]);
                    continue;
                }
                if (++i == extraArguments.Length || extraArguments[i] != _strippingLevel)
                    throw new InvalidOperationException(
                        "dn2cpp: --stripping-level in extra_transpile_args must match the export preset's Stripping Level.");
            }
        }

        public void AppendWasmConfigureArguments(List<string> arguments)
        {
            arguments.Add("-DDN2CPP_WASM_OPTIMIZATION_LEVEL=" + _wasmOptimizationLevel);
        }
    }
}
