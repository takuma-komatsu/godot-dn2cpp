using System;
using System.Collections.Generic;

namespace GodotTools.Export
{
    internal sealed class Dn2CppOptimizationOptions
    {
        private readonly string? _reflectionTrimLevel;
        private readonly bool _trimGodotClasses;
        private readonly bool _sharedGenerics;
        private readonly bool _compressMetadata;
        private readonly string _strippingLevel;
        private readonly string _wasmOptimizationLevel;

        public bool RuntimeIL { get; }

        public Dn2CppOptimizationOptions(Func<string, bool?> getOption, long strippingLevel = 0,
            long wasmOptimizationLevel = 2, long reflectionTrimLevel = 0)
        {
            // Existing presets lack these keys and must inherit the export defaults.
            _trimGodotClasses = getOption("trim_godot_classes") ?? true;
            _sharedGenerics = getOption("shared_generics") ?? true;
            _compressMetadata = getOption("compress_metadata") ?? true;
            RuntimeIL = getOption("runtime_il") ?? false;
            _strippingLevel = strippingLevel switch
            {
                0 => "high",
                1 => "medium",
                2 => "low",
                _ => throw new InvalidOperationException("dn2cpp: Stripping Level must be High, Medium or Low."),
            };
            _reflectionTrimLevel = reflectionTrimLevel switch
            {
                0 => null,
                1 => "none",
                2 => "conservative",
                3 => "aggressive",
                _ => throw new InvalidOperationException("dn2cpp: Reflection Trim Level must be Use Stripping Level, None, Conservative or Aggressive."),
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
            if (_reflectionTrimLevel is not null)
            {
                arguments.Add("--reflection-trim-level");
                arguments.Add(_reflectionTrimLevel);
            }
            if (_trimGodotClasses)
                arguments.Add("--trim-godot-classes");
            if (!_sharedGenerics)
                arguments.Add("--no-shared-generics");
            if (!_compressMetadata)
                arguments.Add("--no-metadata-compression");
            if (RuntimeIL)
                arguments.Add("--runtime-il");
        }

        public void AppendExtraArguments(List<string> arguments, string[] extraArguments, ref bool runtimeIL)
        {
            for (int i = 0; i < extraArguments.Length; i++)
            {
                if (extraArguments[i] == "--ildiet-arg" && i + 1 < extraArguments.Length)
                {
                    arguments.Add(extraArguments[i]);
                    arguments.Add(extraArguments[++i]);
                    continue;
                }
                if (extraArguments[i] == "--runtime-il" && runtimeIL)
                    continue;
                runtimeIL |= extraArguments[i] is "--runtime-il" or "--retain-il";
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
