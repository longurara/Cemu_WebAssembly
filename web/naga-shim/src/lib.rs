//! Minimal C ABI around naga: GLSL (Vulkan flavour, as emitted by Cemu's Latte decompiler) -> WGSL.
//! Exports:
//!   shim_alloc(len) -> ptr, shim_free(ptr, len)
//!   shim_translate(src_ptr, src_len, stage) -> 0 ok / 1 error   (stage: 0 vertex, 1 fragment, 2 compute)
//!   shim_result_ptr() / shim_result_len()   (WGSL on success, error text otherwise)
use naga::back::wgsl;
use naga::front::glsl;
use naga::valid::{Capabilities, ValidationFlags, Validator};

static mut RESULT: Vec<u8> = Vec::new();

const PREAMBLE: &str = "#version 450\n#define VULKAN 100\n";
/// helpers injected after the preamble (WGSL has no isinf/isnan)
const HELPERS: &str = "bool cemu_isinf(float x) { return (floatBitsToUint(x) & 0x7FFFFFFFu) == 0x7F800000u; }\n\
bool cemu_isnan(float x) { return (floatBitsToUint(x) & 0x7FFFFFFFu) > 0x7F800000u; }\n";

#[no_mangle]
pub extern "C" fn shim_alloc(len: usize) -> *mut u8 {
    let mut v = Vec::<u8>::with_capacity(len);
    let p = v.as_mut_ptr();
    std::mem::forget(v);
    p
}

#[no_mangle]
pub unsafe extern "C" fn shim_free(ptr: *mut u8, len: usize) {
    drop(Vec::from_raw_parts(ptr, 0, len));
}

#[no_mangle]
pub extern "C" fn shim_result_ptr() -> *const u8 {
    unsafe { (*std::ptr::addr_of!(RESULT)).as_ptr() }
}

#[no_mangle]
pub extern "C" fn shim_result_len() -> usize {
    unsafe { (*std::ptr::addr_of!(RESULT)).len() }
}

/// Binding offset for the sampler half of a split combined image sampler.
/// Texture keeps the Vulkan binding index, its sampler goes to binding + SAMPLER_BINDING_OFFSET.
pub const SAMPLER_BINDING_OFFSET: u32 = 100;

/// combined sampler type -> (texture type, sampler type)
fn split_sampler_type(t: &str) -> Option<(&'static str, &'static str)> {
    Some(match t {
        "sampler1D" => ("texture1D", "sampler"),
        "sampler2D" => ("texture2D", "sampler"),
        "sampler2DArray" => ("texture2DArray", "sampler"),
        "sampler3D" => ("texture3D", "sampler"),
        "samplerCube" => ("textureCube", "sampler"),
        "samplerCubeArray" => ("textureCubeArray", "sampler"),
        "sampler2DShadow" => ("texture2D", "samplerShadow"),
        "sampler1DShadow" => ("texture2D", "samplerShadow"), // WGSL has no 1D depth textures, bound as 2D
        "sampler2DArrayShadow" => ("texture2DArray", "samplerShadow"),
        "samplerCubeShadow" => ("textureCube", "samplerShadow"),
        "samplerCubeArrayShadow" => ("textureCubeArray", "samplerShadow"),
        "isampler1D" => ("itexture1D", "sampler"),
        "usampler1D" => ("utexture1D", "sampler"),
        "isampler2D" => ("itexture2D", "sampler"),
        "usampler2D" => ("utexture2D", "sampler"),
        "isampler2DArray" => ("itexture2DArray", "sampler"),
        "usampler2DArray" => ("utexture2DArray", "sampler"),
        "isampler3D" => ("itexture3D", "sampler"),
        "usampler3D" => ("utexture3D", "sampler"),
        "isamplerCube" => ("itextureCube", "sampler"),
        "usamplerCube" => ("utextureCube", "sampler"),
        _ => return None,
    })
}

fn is_ident_start(c: u8) -> bool {
    c.is_ascii_alphabetic() || c == b'_'
}
fn is_ident_char(c: u8) -> bool {
    c.is_ascii_alphanumeric() || c == b'_'
}

/// replace identifiers found in `map` by their replacement
fn replace_idents(line: &str, map: &[(String, String)]) -> String {
    if map.is_empty() {
        return line.to_string();
    }
    let b = line.as_bytes();
    let mut out = String::with_capacity(line.len() + 32);
    let mut i = 0;
    while i < b.len() {
        if is_ident_start(b[i]) {
            let s = i;
            while i < b.len() && is_ident_char(b[i]) {
                i += 1;
            }
            let ident = &line[s..i];
            match map.iter().find(|(k, _)| k == ident) {
                Some((_, v)) => out.push_str(v),
                None => out.push_str(ident),
            }
        } else {
            let ch = line[i..].chars().next().unwrap();
            out.push(ch);
            i += ch.len_utf8();
        }
    }
    out
}

/// parse "TEXTURE_LAYOUT(gl, set, binding) uniform <type> <name>;"
/// or raw Vulkan GLSL "layout(set = S, binding = B) uniform <type> <name>;" / "layout(binding = B) uniform <type> <name>;"
fn parse_texture_decl(t: &str) -> Option<(u32, u32, String, String)> {
    if let Some(rest) = t.strip_prefix("TEXTURE_LAYOUT(") {
        let close = rest.find(')')?;
        let nums: Vec<u32> = rest[..close].split(',').filter_map(|x| x.trim().parse().ok()).collect();
        if nums.len() != 3 {
            return None;
        }
        let mut toks = rest[close + 1..].split_whitespace();
        if toks.next()? != "uniform" {
            return None;
        }
        let ty = toks.next()?.to_string();
        let name = toks.next()?.trim_end_matches(';').to_string();
        return Some((nums[1], nums[2], ty, name));
    }
    if let Some(rest) = t.strip_prefix("layout(").or_else(|| t.strip_prefix("layout (")) {
        let close = rest.find(')')?;
        let qualifiers = &rest[..close];
        let mut set: u32 = 0;
        let mut binding: Option<u32> = None;
        for part in qualifiers.split(',') {
            let p = part.trim();
            if let Some(v) = p.strip_prefix("set") {
                if let Some(eq) = v.trim_start().strip_prefix('=') {
                    if let Ok(n) = eq.trim().parse::<u32>() {
                        set = n;
                    }
                }
            } else if let Some(v) = p.strip_prefix("binding") {
                if let Some(eq) = v.trim_start().strip_prefix('=') {
                    if let Ok(n) = eq.trim().parse::<u32>() {
                        binding = Some(n);
                    }
                }
            }
        }
        let binding = binding?;
        let mut toks = rest[close + 1..].split_whitespace();
        if toks.next()? != "uniform" {
            return None;
        }
        let ty = toks.next()?.to_string();
        if split_sampler_type(&ty).is_none() {
            return None;
        }
        let name = toks.next()?.trim_end_matches(';').to_string();
        return Some((set, binding, ty, name));
    }
    None
}

/// naga's GLSL frontend has no textureGather. Emulate it per texture with four texelFetch calls
/// (supporting component 0 default, explicit component 0..3, integer samplers, and shadow ref compare).
fn gather_helper(ty: &str, name: &str) -> String {
    let s = format!("{ty}({name}_t, {name}_s)");
    match ty {
        "sampler2D" => format!(
            "vec4 cemu_gather_{name}(vec2 uv, int comp) {{\n\
             ivec2 sz = textureSize({s}, 0);\n\
             ivec2 i = ivec2(floor(uv * vec2(sz) - 0.5));\n\
             ivec2 m = sz - ivec2(1);\n\
             vec4 t0 = texelFetch({s}, clamp(i + ivec2(0, 1), ivec2(0), m), 0);\n\
             vec4 t1 = texelFetch({s}, clamp(i + ivec2(1, 1), ivec2(0), m), 0);\n\
             vec4 t2 = texelFetch({s}, clamp(i + ivec2(1, 0), ivec2(0), m), 0);\n\
             vec4 t3 = texelFetch({s}, clamp(i, ivec2(0), m), 0);\n\
             if (comp == 1) return vec4(t0.y, t1.y, t2.y, t3.y);\n\
             if (comp == 2) return vec4(t0.z, t1.z, t2.z, t3.z);\n\
             if (comp == 3) return vec4(t0.w, t1.w, t2.w, t3.w);\n\
             return vec4(t0.x, t1.x, t2.x, t3.x);\n}}\n\
             vec4 cemu_gather_{name}(vec2 uv) {{ return cemu_gather_{name}(uv, 0); }}\n"
        ),
        "sampler2DArray" => format!(
            "vec4 cemu_gather_{name}(vec3 uvl, int comp) {{\n\
             ivec2 sz = textureSize({s}, 0).xy;\n\
             ivec2 i = ivec2(floor(uvl.xy * vec2(sz) - 0.5));\n\
             ivec2 m = sz - ivec2(1);\n\
             int l = int(uvl.z + 0.5);\n\
             vec4 t0 = texelFetch({s}, ivec3(clamp(i + ivec2(0, 1), ivec2(0), m), l), 0);\n\
             vec4 t1 = texelFetch({s}, ivec3(clamp(i + ivec2(1, 1), ivec2(0), m), l), 0);\n\
             vec4 t2 = texelFetch({s}, ivec3(clamp(i + ivec2(1, 0), ivec2(0), m), l), 0);\n\
             vec4 t3 = texelFetch({s}, ivec3(clamp(i, ivec2(0), m), l), 0);\n\
             if (comp == 1) return vec4(t0.y, t1.y, t2.y, t3.y);\n\
             if (comp == 2) return vec4(t0.z, t1.z, t2.z, t3.z);\n\
             if (comp == 3) return vec4(t0.w, t1.w, t2.w, t3.w);\n\
             return vec4(t0.x, t1.x, t2.x, t3.x);\n}}\n\
             vec4 cemu_gather_{name}(vec3 uvl) {{ return cemu_gather_{name}(uvl, 0); }}\n"
        ),
        "isampler2D" => format!(
            "ivec4 cemu_gather_{name}(vec2 uv, int comp) {{\n\
             ivec2 sz = textureSize({s}, 0);\n\
             ivec2 i = ivec2(floor(uv * vec2(sz) - 0.5));\n\
             ivec2 m = sz - ivec2(1);\n\
             ivec4 t0 = texelFetch({s}, clamp(i + ivec2(0, 1), ivec2(0), m), 0);\n\
             ivec4 t1 = texelFetch({s}, clamp(i + ivec2(1, 1), ivec2(0), m), 0);\n\
             ivec4 t2 = texelFetch({s}, clamp(i + ivec2(1, 0), ivec2(0), m), 0);\n\
             ivec4 t3 = texelFetch({s}, clamp(i, ivec2(0), m), 0);\n\
             if (comp == 1) return ivec4(t0.y, t1.y, t2.y, t3.y);\n\
             if (comp == 2) return ivec4(t0.z, t1.z, t2.z, t3.z);\n\
             if (comp == 3) return ivec4(t0.w, t1.w, t2.w, t3.w);\n\
             return ivec4(t0.x, t1.x, t2.x, t3.x);\n}}\n\
             ivec4 cemu_gather_{name}(vec2 uv) {{ return cemu_gather_{name}(uv, 0); }}\n"
        ),
        "usampler2D" => format!(
            "uvec4 cemu_gather_{name}(vec2 uv, int comp) {{\n\
             ivec2 sz = textureSize({s}, 0);\n\
             ivec2 i = ivec2(floor(uv * vec2(sz) - 0.5));\n\
             ivec2 m = sz - ivec2(1);\n\
             uvec4 t0 = texelFetch({s}, clamp(i + ivec2(0, 1), ivec2(0), m), 0);\n\
             uvec4 t1 = texelFetch({s}, clamp(i + ivec2(1, 1), ivec2(0), m), 0);\n\
             uvec4 t2 = texelFetch({s}, clamp(i + ivec2(1, 0), ivec2(0), m), 0);\n\
             uvec4 t3 = texelFetch({s}, clamp(i, ivec2(0), m), 0);\n\
             if (comp == 1) return uvec4(t0.y, t1.y, t2.y, t3.y);\n\
             if (comp == 2) return uvec4(t0.z, t1.z, t2.z, t3.z);\n\
             if (comp == 3) return uvec4(t0.w, t1.w, t2.w, t3.w);\n\
             return uvec4(t0.x, t1.x, t2.x, t3.x);\n}}\n\
             uvec4 cemu_gather_{name}(vec2 uv) {{ return cemu_gather_{name}(uv, 0); }}\n"
        ),
        "sampler2DShadow" => format!(
            "vec4 cemu_gather_{name}(vec2 uv, float refz) {{\n\
             vec2 inv = 1.0 / vec2(textureSize({s}, 0));\n\
             vec2 b = (floor(uv / inv - 0.5) + 0.5) * inv;\n\
             return vec4(texture({s}, vec3(b + vec2(0.0, inv.y), refz)),\n\
             texture({s}, vec3(b + inv, refz)),\n\
             texture({s}, vec3(b + vec2(inv.x, 0.0), refz)),\n\
             texture({s}, vec3(b, refz)));\n}}\n"
        ),
        _ => String::new(),
    }
}

/// vertex shaders can not use implicit derivatives: "texture(a, b)" -> "textureLod(a, b, 0.0)"
fn rewrite_texture_to_lod(line: &str) -> String {
    let b = line.as_bytes();
    let mut out = String::with_capacity(line.len() + 16);
    let mut i = 0;
    while i < b.len() {
        let is_call = line[i..].starts_with("texture(") && (i == 0 || !is_ident_char(b[i - 1]));
        if !is_call {
            let ch = line[i..].chars().next().unwrap();
            out.push(ch);
            i += ch.len_utf8();
            continue;
        }
        // find the matching closing parenthesis
        let start = i + "texture(".len();
        let mut depth = 1;
        let mut j = start;
        while j < b.len() && depth > 0 {
            match b[j] {
                b'(' => depth += 1,
                b')' => depth -= 1,
                _ => {}
            }
            j += 1;
        }
        if depth != 0 {
            out.push_str(&line[i..]);
            break;
        }
        let args = rewrite_texture_to_lod(&line[start..j - 1]);
        if args.trim_start().starts_with("sampler2DArrayShadow(") {
            // naga has no textureLod for sampler2DArrayShadow; textureGrad on shadow samplers samples level 0
            out.push_str("textureGrad(");
            out.push_str(&args);
            out.push_str(", vec2(0.0), vec2(0.0))");
        } else {
            out.push_str("textureLod(");
            out.push_str(&args);
            out.push_str(", 0.0)");
        }
        i = j;
    }
    out
}

/// "textureGather(name, ...)" -> "cemu_gather_name(...)"
fn rewrite_gather(line: &str) -> String {
    let mut out = String::with_capacity(line.len());
    let mut rest = line;
    while let Some(p) = rest.find("textureGather(") {
        out.push_str(&rest[..p]);
        let after = &rest[p + "textureGather(".len()..];
        match after.find(',') {
            Some(c) if after[..c].trim().chars().all(|ch| ch.is_ascii_alphanumeric() || ch == '_') => {
                out.push_str("cemu_gather_");
                out.push_str(after[..c].trim());
                out.push('(');
                rest = &after[c + 1..];
            }
            _ => {
                out.push_str("textureGather(");
                rest = after;
            }
        }
    }
    out.push_str(rest);
    out
}

/// Make Cemu's GLSL digestible for naga: Vulkan flavour (glslang defines VULKAN for Vulkan
/// clients), version 450, no #extension lines, no gl_PerVertex redeclaration, no 'uniform'
/// qualifier on block members, combined image samplers split into texture + sampler.
fn preprocess(src: &str) -> String {
    let mut out = String::with_capacity(src.len() + 1024);
    let mut version_done = false;
    let mut skip_per_vertex = false;
    let mut in_uniform_block = false;
    let mut samplers: Vec<(String, String)> = vec![
        ("isinf".to_string(), "cemu_isinf".to_string()),
        ("isnan".to_string(), "cemu_isnan".to_string()),
    ];
    let uses_gather = src.contains("textureGather(");
    for line in src.lines() {
        let t = line.trim();
        if t.starts_with("#version") {
            out.push_str(PREAMBLE);
            out.push_str(HELPERS);
            version_done = true;
            continue;
        }
        if t.starts_with("#extension") {
            continue;
        }
        // WebGPU has no point size (points are always 1px)
        if t.starts_with("gl_PointSize") {
            continue;
        }
        if skip_per_vertex {
            if t.starts_with("};") {
                skip_per_vertex = false;
            }
            continue;
        }
        if t == "out gl_PerVertex" || t.starts_with("out gl_PerVertex") {
            skip_per_vertex = !t.ends_with(';');
            continue;
        }
        if !t.starts_with('#') && t.contains("uniform") && !t.ends_with(';') && !t.contains('(') || (t.starts_with("UNIFORM_BUFFER_LAYOUT") && !t.ends_with(';')) || (t.starts_with("layout(") && t.contains("uniform") && !t.ends_with(';')) {
            in_uniform_block = true;
        }
        if in_uniform_block {
            if t.starts_with("};") || t == "}" {
                in_uniform_block = false;
            }
            if let Some(m) = t.strip_prefix("uniform ") {
                out.push_str(m);
                out.push('\n');
                continue;
            }
        }
        if let Some((set, binding, ty, name)) = parse_texture_decl(t) {
            if let Some((tex_ty, smp_ty)) = split_sampler_type(&ty) {
                out.push_str(&format!(
                    "layout(set = {set}, binding = {binding}) uniform {tex_ty} {name}_t;\nlayout(set = {set}, binding = {}) uniform {smp_ty} {name}_s;\n",
                    binding + SAMPLER_BINDING_OFFSET
                ));
                if uses_gather {
                    out.push_str(&gather_helper(&ty, &name));
                }
                // 1D shadow textures are bound as 2D (WGSL has no 1D depth textures); the vec3 coordinate
                // (u, unused, ref) works unchanged for sampler2DShadow
                let ctor = if ty == "sampler1DShadow" { "sampler2DShadow" } else { ty.as_str() };
                samplers.push((name.clone(), format!("{ctor}({name}_t, {name}_s)")));
                continue;
            }
        }
        let line = if uses_gather { rewrite_gather(line) } else { line.to_string() };
        out.push_str(&replace_idents(&line, &samplers));
        out.push('\n');
    }
    if !version_done {
        out.insert_str(0, HELPERS);
        out.insert_str(0, PREAMBLE);
    }
    out
}

#[no_mangle]
pub unsafe extern "C" fn shim_preprocess_only(ptr: *const u8, len: usize) {
    let bytes = std::slice::from_raw_parts(ptr, len);
    let src = String::from_utf8_lossy(bytes);
    *std::ptr::addr_of_mut!(RESULT) = preprocess(&src).into_bytes();
}

// Transform feedback emulation (WebGPU has none): every XfbBlock becomes a private int array, and its
// contents leave the vertex shader as flat ivec4 varyings at locations 15, 14, ... (one per 16 bytes,
// buffers in ascending order). The vertex is placed as a point on texel (vertexIndex * T + instanceIndex)
// of a 4096x1 RGBA32Uint target; the renderer draws T instances and its fragment shader picks group
// (x % T). T = total number of 16 byte groups over all streamout buffers.
fn rewrite_xfb(src: &str) -> String {
    let lines: Vec<&str> = src.lines().collect();
    let mut out: Vec<String> = Vec::new();
    let mut groups: Vec<(String, u32)> = Vec::new(); // (array name, group index within array)
    let mut i = 0;
    while i < lines.len() {
        let l = lines[i].trim();
        if l.starts_with("XFB_BLOCK_LAYOUT(") && l.contains(" out XfbBlock") {
            // XFB_BLOCK_LAYOUT(b, stride, loc) out XfbBlockN / { / layout(...) int sbN[K]; / };
            let mut j = i + 1;
            while j < lines.len() && !lines[j].trim().starts_with("};") {
                let t = lines[j].trim();
                if let Some(p) = t.find(" int ") {
                    let decl = &t[p + 5..]; // sbN[K];
                    if let (Some(a), Some(b)) = (decl.find('['), decl.find(']')) {
                        let name = decl[..a].to_string();
                        let n: u32 = decl[a + 1..b].trim().parse().unwrap_or(4);
                        out.push(format!("int {}[{}];", name, n));
                        for g in 0..(n + 3) / 4 {
                            groups.push((format!("{}:{}", name, n), g));
                        }
                    }
                }
                j += 1;
            }
            i = j + 1;
            continue;
        }
        out.push(lines[i].to_string());
        i += 1;
    }
    if groups.is_empty() {
        return src.to_string();
    }
    let t = groups.len();
    let mut decls = String::new();
    let mut assigns = String::new();
    for (k, (key, g)) in groups.iter().enumerate() {
        let mut it = key.split(':');
        let name = it.next().unwrap();
        let n: u32 = it.next().unwrap().parse().unwrap();
        decls.push_str(&format!("layout(location = {}) flat out ivec4 cemu_xfb{};\n", 15 - k, k));
        let comp: Vec<String> = (0..4)
            .map(|c| {
                let idx = g * 4 + c;
                if idx < n { format!("{}[{}]", name, idx) } else { "0".to_string() }
            })
            .collect();
        assigns.push_str(&format!("cemu_xfb{} = ivec4({});\n", k, comp.join(", ")));
    }
    // column = instance, row = vertex inside a 16 row band; the band (16 byte group) is chosen by the renderer viewport
    let _ = t;
    assigns.push_str(
        // texel L = instance * 16 + vertex in a 4096 x 16 band (65536 slots): many instances of <= 16 vertices
        // (MK8 particles) and one instance of up to 65536 vertices (DKC Tropical Freeze skinning) both fit
        "{ int cemu_xfbL = int(gl_InstanceIndex) * 16 + int(gl_VertexIndex);\ngl_Position = vec4((float(cemu_xfbL & 4095) + 0.5) / 2048.0 - 1.0, 1.0 - (float(cemu_xfbL >> 12) + 0.5) / 8.0, 0.5, 1.0); }\n",
    );
    let mut s = out.join("\n");
    // declarations before main, assignments before the closing brace of main
    if let Some(mp) = s.find("void main()") {
        s.insert_str(mp, &decls);
        let mp = mp + decls.len();
        if let Some(open) = s[mp..].find('{').map(|o| o + mp) {
            let mut depth = 0i32;
            let bytes = s.as_bytes();
            let mut close = None;
            for (p, &ch) in bytes.iter().enumerate().skip(open) {
                if ch == b'{' {
                    depth += 1;
                } else if ch == b'}' {
                    depth -= 1;
                    if depth == 0 {
                        close = Some(p);
                        break;
                    }
                }
            }
            if let Some(c) = close {
                s.insert_str(c, &assigns);
            }
        }
    }
    s
}

fn translate(src: &str, stage: u32) -> Result<String, String> {
    let xfb;
    let src = if stage == 0 && src.contains(" out XfbBlock") {
        xfb = rewrite_xfb(src);
        &xfb
    } else {
        src
    };
    let mut pre = preprocess(src);
    if stage == 0 && pre.contains("texture(") {
        pre = pre.lines().map(rewrite_texture_to_lod).collect::<Vec<_>>().join("\n");
    }
    let src = &pre;
    let stage = match stage {
        0 => naga::ShaderStage::Vertex,
        1 => naga::ShaderStage::Fragment,
        _ => naga::ShaderStage::Compute,
    };
    let mut frontend = glsl::Frontend::default();
    let module = frontend
        .parse(&glsl::Options::from(stage), src)
        .map_err(|e| e.emit_to_string(src))?;
    let info = Validator::new(ValidationFlags::all(), Capabilities::all())
        .validate(&module)
        .map_err(|e| e.emit_to_string(src))?;
    wgsl::write_string(&module, &info, wgsl::WriterFlags::empty()).map_err(|e| e.to_string())
}

#[no_mangle]
pub unsafe extern "C" fn shim_translate(ptr: *const u8, len: usize, stage: u32) -> u32 {
    let bytes = std::slice::from_raw_parts(ptr, len);
    let src = String::from_utf8_lossy(bytes);
    let (code, out) = match translate(&src, stage) {
        Ok(s) => (0, s),
        Err(e) => (1, e),
    };
    *std::ptr::addr_of_mut!(RESULT) = out.into_bytes();
    code
}
