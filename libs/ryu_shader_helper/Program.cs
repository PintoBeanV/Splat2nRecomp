// SPDX-License-Identifier: GPL-3.0-or-later
// Splat2nRecomp shader helper (game-agnostic): Maxwell machine code -> GLSL for our Vulkan renderer, using Ryujinx's shader
// translator (Ryujinx.Graphics.Shader, MIT, refs/ryujinx-src; built by tools/33_build_shader_helper.ps1). Its control
// flow is structured; ours turns any stage with jumps into a for(;;) switch dispatcher that the GPU compiler cannot
// optimise (PERFORMANCE.md: tutorial GPU 35 -> 10 ms per frame).
// Runs as a child of the game (runtime/nvn/nvn_vk_ryu.c) and serves requests on stdin / stdout until stdin closes:
//   request  : u32 'SPRQ', u32 stage (0 vertex, 1 fragment), u32 flags (bit 0: NVN depth "near = -w" fix), u32 size, code
//   response : u32 status (0 ok, else failed), u32 size, UTF-8 text (GLSL, or the reason)
// The bindings are moved to our layout (as tools/31_ryu_adapt.py): <p>_cN -> std430 buffer set 0 binding base + N;
// <p>_t_tcb_X -> set 1 binding base + (X - 8) / 2; <p>_sK -> set 0 binding base + 20 + K (base: vertex 0, fragment 40);
// Ryujinx's support buffer is dropped (render scale 1, no BGRA swap, no alpha test). Anything else unmapped = failed.
using Ryujinx.Graphics.Shader;
using Ryujinx.Graphics.Shader.Translation;
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;

namespace Splat.ShaderHelper
{
    class Program
    {
        private class GpuAccessor : IGpuAccessor      // as Ryujinx.ShaderTools' (bindings are rewritten in the text afterwards)
        {
            private readonly byte[] _data;
            private int _textures, _images;
            public GpuAccessor(byte[] data) { _data = data; }
            public SetBindingPair CreateConstantBufferBinding(int index) => new(0, index + 1);
            public SetBindingPair CreateImageBinding(int count, bool isBuffer) { int b = _images; _images += count; return new(3, b); }
            public SetBindingPair CreateStorageBufferBinding(int index) => new(1, index);
            public SetBindingPair CreateTextureBinding(int count, bool isBuffer) { int b = _textures; _textures += count; return new(2, b); }
            public ReadOnlySpan<ulong> GetCode(ulong address, int minimumSize) => MemoryMarshal.Cast<byte, ulong>(new ReadOnlySpan<byte>(_data)[(int)address..]);
            public int QuerySamplerArrayLengthFromPool() => 32;
            public int QueryTextureArrayLengthFromBuffer(int slot) => 32;
            public int QueryTextureArrayLengthFromPool() => 32;
        }

        static readonly string[] DropExt = { "GL_ARB_shader_ballot", "GL_ARB_shader_group_vote", "GL_EXT_shader_image_load_formatted",
                                             "GL_ARB_fragment_shader_interlock", "GL_NV_viewport_array2" };

        static string Adapt(string s, int stage, bool depthFix)
        {
            int b = stage == 1 ? 40 : 0;
            foreach (string e in DropExt) s = s.Replace("#extension " + e + " : enable\n", "");
            var sb = Regex.Match(s, @"layout \(set = 0, binding = 0, std140\) uniform _support_buffer\s*\{.*?\}\s*support_buffer;\n", RegexOptions.Singleline);
            if (sb.Success)
            {
                s = s.Remove(sb.Index, sb.Length);
                s = Regex.Replace(s, @"support_buffer\.render_scale\[[^\]]*\]", "1.0");
                s = Regex.Replace(s, @"support_buffer\.is_bgra\[[^\]]*\]", "0u");
                s = s.Replace("support_buffer.alpha_test", "0u").Replace("support_buffer.frag_scale_count", "0");
                if (s.Contains("support_buffer.")) throw new Exception("support_buffer field still used");
            }
            s = Regex.Replace(s, @"layout \(set = 0, binding = \d+, std140\) uniform _(\w+?)_c(\d+)\s*\{\s*precise vec4 data\[\d+\];\s*\}",
                m => $"layout(std430, set = 0, binding = {b + int.Parse(m.Groups[2].Value)}) readonly buffer CB{m.Groups[1].Value}{m.Groups[2].Value}\n{{\n    precise vec4 data[];\n}}");
            s = Regex.Replace(s, @"layout \(binding = \d+, set = 2\) uniform (\w+) (\w+?)_t_tcb_([0-9A-F]+);",
                m => $"layout(set = 1, binding = {b + (Convert.ToInt32(m.Groups[3].Value, 16) - 8) / 2}) uniform {m.Groups[1].Value} {m.Groups[2].Value}_t_tcb_{m.Groups[3].Value};");
            s = Regex.Replace(s, @"layout \(set = 1, binding = \d+, std430\) buffer _(\w+?)_s(\d+)",
                m => $"layout(std430, set = 0, binding = {b + 20 + int.Parse(m.Groups[2].Value)}) buffer _{m.Groups[1].Value}_s{m.Groups[2].Value}");
            var other = Regex.Match(s, @"layout \([^)]*set = [1-9][^)]*\)[^;{]*");
            if (other.Success) throw new Exception("unmapped declaration: " + other.Value);
            if (stage == 0 && depthFix)
            {
                var mains = Regex.Matches(s, @"\bvoid main\(\)");
                if (mains.Count != 1) throw new Exception("vertex main() found " + mains.Count + " times");
                s = Regex.Replace(s, @"\bvoid main\(\)", "void ryu_main()");
                s += "\nvoid main() { ryu_main(); gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5; }\n";
            }
            return s;
        }

        static void Main(string[] args)
        {
            using Stream inp = Console.OpenStandardInput(), outp = Console.OpenStandardOutput();
            var r = new BinaryReader(inp); var w = new BinaryWriter(outp);
            while (true)
            {
                uint magic;
                try { magic = r.ReadUInt32(); } catch (EndOfStreamException) { return; }
                if (magic != 0x51525053) return;      // 'SPRQ'
                int stage = (int)r.ReadUInt32(); uint flags = r.ReadUInt32(); int size = (int)r.ReadUInt32();
                byte[] code = r.ReadBytes(size);
                uint status = 0; string text;
                try
                {
                    var ctx = Translator.CreateContext(0, new GpuAccessor(code), new TranslationOptions(TargetLanguage.Glsl, TargetApi.Vulkan, TranslationFlags.DebugMode));
                    ShaderProgram p = ctx.Translate();
                    if ((stage == 0 && p.Info.Stage != ShaderStage.Vertex) || (stage == 1 && p.Info.Stage != ShaderStage.Fragment))
                        throw new Exception("stage is " + p.Info.Stage);
                    text = Adapt(p.Code, stage, (flags & 1) != 0);
                }
                catch (Exception e) { status = 1; text = e.GetType().Name + ": " + e.Message; }
                byte[] t = Encoding.UTF8.GetBytes(text);
                w.Write(status); w.Write((uint)t.Length); w.Write(t); w.Flush();
            }
        }
    }
}
