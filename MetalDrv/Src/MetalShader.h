// Translates a GLSL ES 3.0 vertex and fragment shader pair into MSL with glslang and SPIRV-Cross. Plain
// types only, so the engine side can include it, see MetalBackend.h.
//
// The bindings follow fixed rules, which the caller's buffers and vertex descriptors keep to:
//   buffer 0                  the stage's loose uniforms, at the offsets Uniforms lists
//   buffer 1                  the Scene uniform block
//   buffer 2 and up           vertex buffers, METAL_FIRST_VERTEX_BUFFER
//   texture and sampler N     the sampler named sN, other samplers the next free slots, see Textures
//   attribute N               the vertex input named Attributes[N]
// Varyings are matched by name across the stages.

#ifndef HEADER_METALSHADER
#define HEADER_METALSHADER

enum
{
	METAL_UNIFORM_BUFFER		= 0,
	METAL_SCENE_BUFFER			= 1,
	METAL_FIRST_VERTEX_BUFFER	= 2,
	METAL_MAX_SHADER_UNIFORMS	= 48,
	METAL_MAX_SHADER_TEXTURES	= 16,
};

enum EMetalShaderStage { MSS_Vertex, MSS_Fragment, MSS_Max };

struct FMetalShaderUniform
{
	char	Name[32];
	int		Offset,
			Size;
};

struct FMetalShaderResult
{
	char*				Source[MSS_Max];		// MSL with entry point main0, free with MetalFreeShaderResult.
	int					UniformSize[MSS_Max];	// Bytes of the stage's buffer 0, 0 without loose uniforms.
	int					NumUniforms[MSS_Max];
	FMetalShaderUniform	Uniforms[MSS_Max][METAL_MAX_SHADER_UNIFORMS];
	int					NumTextures;			// Slots used, by either stage.
	char				Textures[METAL_MAX_SHADER_TEXTURES][32];	// The sampler in each slot, empty for none.
	char				Error[4096];
};

// GLSL in, MSL out. Each source has its version line, which may be 300 es. FragmentOutputs has a bit per
// fragment output location to keep, the others are left out for targets without those attachments.
// FlipY turns the vertex shader's output upside down, for fullscreen passes whose GLSL reads textures
// stored bottom up as in GL, while Metal stores what it draws top down.
bool MetalTranslateShaders(const char* VertexGLSL,const char* FragmentGLSL,const char* const* Attributes,int NumAttributes,unsigned FragmentOutputs,bool FlipY,FMetalShaderResult* Result);
void MetalFreeShaderResult(FMetalShaderResult* Result);

#endif
