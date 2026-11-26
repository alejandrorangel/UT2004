// See MetalShader.h. glslang links the pair under relaxed Vulkan rules, which gather the loose uniforms
// of each stage into a uniform block, and SPIRV-Cross writes the MSL with the bindings of MetalShader.h.

#include <glslang/Public/ShaderLang.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/SPIRV/GlslangToSpv.h>
#include <spirv_cross/spirv_msl.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "MetalShader.h"

// glslang makes SPIR-V from ES shaders only from 3.10, which accepts what 3.00 does.
static std::string ToES310(const char* Source)
{
	std::string Text(Source);
	const char* Old = "#version 300 es";
	size_t At = Text.find(Old);
	if( At != std::string::npos )
		Text.replace(At,strlen(Old),"#version 310 es");
	return Text;
}

static void Fail(FMetalShaderResult* Result,const char* What,const char* Log)
{
	snprintf(Result->Error,sizeof(Result->Error),"%s: %s",What,Log ? Log : "");
}

static void CopyName(char* Out,size_t Size,const std::string& Name)
{
	snprintf(Out,Size,"%s",Name.c_str());
}

// Texture slot of a sampler, by its sN name or the next free one.
static int TextureSlot(FMetalShaderResult* Result,const std::string& Name)
{
	for( int i=0; i<Result->NumTextures; i++ )
		if( Name == Result->Textures[i] )
			return i;
	int Slot = -1;
	if( Name.size() > 1 && Name[0] == 's' && Name.find_first_not_of("0123456789",1) == std::string::npos )
		Slot = atoi(Name.c_str() + 1);
	if( Slot < 0 || Slot >= METAL_MAX_SHADER_TEXTURES || Result->Textures[Slot][0] )
		for( Slot = 0; Slot < METAL_MAX_SHADER_TEXTURES && Result->Textures[Slot][0]; Slot++ );
	if( Slot >= METAL_MAX_SHADER_TEXTURES )
		return -1;
	CopyName(Result->Textures[Slot],sizeof(Result->Textures[Slot]),Name);
	if( Slot + 1 > Result->NumTextures )
		Result->NumTextures = Slot + 1;
	return Slot;
}

static bool ToMSL(const std::vector<unsigned>& SPIRV,EMetalShaderStage Stage,const char* const* Attributes,int NumAttributes,unsigned FragmentOutputs,bool FlipY,FMetalShaderResult* Result)
{
	try
	{
		spirv_cross::CompilerMSL MSL(SPIRV);
		spirv_cross::CompilerMSL::Options Options = MSL.get_msl_options();
		Options.platform = spirv_cross::CompilerMSL::Options::macOS;
		Options.set_msl_version(2,3);
		// gl_PointSize is set for point lists, which the device draws without.
		Options.enable_point_size_builtin = false;
		if( Stage == MSS_Fragment )
			Options.enable_frag_output_mask = FragmentOutputs;
		MSL.set_msl_options(Options);
		spirv_cross::CompilerGLSL::Options Common = MSL.get_common_options();
		// The GLSL turns depth into GL's -1 to 1, Metal's runs from 0.
		Common.vertex.fixup_clipspace = true;
		Common.vertex.flip_vert_y = FlipY;
		MSL.set_common_options(Common);

		spv::ExecutionModel Model = Stage == MSS_Vertex ? spv::ExecutionModelVertex : spv::ExecutionModelFragment;
		spirv_cross::ShaderResources Resources = MSL.get_shader_resources();
		for( const spirv_cross::Resource& Block : Resources.uniform_buffers )
		{
			std::string Name = MSL.get_name(Block.id);
			if( Name.empty() )
				Name = Block.name;
			bool Scene = Name == "Scene" || Block.name == "Scene";
			// glslang may give the loose uniforms' block and Scene the same binding, so each gets one of its own here.
			spirv_cross::MSLResourceBinding Binding;
			Binding.stage		= Model;
			Binding.desc_set	= 0;
			Binding.binding		= Scene ? METAL_SCENE_BUFFER : METAL_UNIFORM_BUFFER;
			Binding.msl_buffer	= Binding.binding;
			MSL.set_decoration(Block.id,spv::DecorationDescriptorSet,Binding.desc_set);
			MSL.set_decoration(Block.id,spv::DecorationBinding,Binding.binding);
			MSL.add_msl_resource_binding(Binding);
			if( Scene )
				continue;
			// The loose uniforms, glslang's gl_DefaultUniformBlock.
			const spirv_cross::SPIRType& Type = MSL.get_type(Block.base_type_id);
			// The MSL struct is padded to its alignment, which the declared size leaves out.
			Result->UniformSize[Stage] = ((int)MSL.get_declared_struct_size(Type) + 15) & ~15;
			for( unsigned i=0; i<Type.member_types.size() && Result->NumUniforms[Stage] < METAL_MAX_SHADER_UNIFORMS; i++ )
			{
				FMetalShaderUniform& Out = Result->Uniforms[Stage][Result->NumUniforms[Stage]++];
				CopyName(Out.Name,sizeof(Out.Name),MSL.get_member_name(Type.self,i));
				Out.Offset	= (int)MSL.type_struct_member_offset(Type,i);
				Out.Size	= (int)MSL.get_declared_struct_member_size(Type,i);
			}
		}
		for( const spirv_cross::Resource& Image : Resources.sampled_images )
		{
			int Slot = TextureSlot(Result,MSL.get_name(Image.id));
			if( Slot < 0 )
			{
				Fail(Result,"MSL","too many samplers");
				return false;
			}
			spirv_cross::MSLResourceBinding Binding;
			Binding.stage		= Model;
			Binding.desc_set	= 0;
			Binding.binding		= 16 + Slot;
			Binding.msl_texture	= Slot;
			Binding.msl_sampler	= Slot;
			MSL.set_decoration(Image.id,spv::DecorationDescriptorSet,Binding.desc_set);
			MSL.set_decoration(Image.id,spv::DecorationBinding,Binding.binding);
			MSL.add_msl_resource_binding(Binding);
		}
		if( Stage == MSS_Vertex )
			for( const spirv_cross::Resource& Input : Resources.stage_inputs )
			{
				std::string Name = MSL.get_name(Input.id);
				int Location = -1;
				for( int i=0; i<NumAttributes; i++ )
					if( Name == Attributes[i] )
						Location = i;
				if( Location < 0 )
				{
					Fail(Result,"MSL",("unknown vertex input " + Name).c_str());
					return false;
				}
				MSL.set_decoration(Input.id,spv::DecorationLocation,Location);
			}

		std::string Source = MSL.compile();
		Result->Source[Stage] = strdup(Source.c_str());
		return true;
	}
	catch( const std::exception& Error )
	{
		Fail(Result,"SPIRV-Cross",Error.what());
		return false;
	}
}

bool MetalTranslateShaders(const char* VertexGLSL,const char* FragmentGLSL,const char* const* Attributes,int NumAttributes,unsigned FragmentOutputs,bool FlipY,FMetalShaderResult* Result)
{
	memset(Result,0,sizeof(*Result));
	static std::once_flag Initialized;
	std::call_once(Initialized,[]{ glslang::InitializeProcess(); });

	std::string Sources[MSS_Max] = { ToES310(VertexGLSL), ToES310(FragmentGLSL) };
	const EShLanguage Languages[MSS_Max] = { EShLangVertex, EShLangFragment };
	const EShMessages Messages = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
	std::unique_ptr<glslang::TShader> Shaders[MSS_Max];
	glslang::TProgram Program;
	for( int Stage=0; Stage<MSS_Max; Stage++ )
	{
		const char* Text = Sources[Stage].c_str();
		Shaders[Stage].reset(new glslang::TShader(Languages[Stage]));
		glslang::TShader& Shader = *Shaders[Stage];
		Shader.setStrings(&Text,1);
		Shader.setEnvInput(glslang::EShSourceGlsl,Languages[Stage],glslang::EShClientVulkan,100);
		Shader.setEnvClient(glslang::EShClientVulkan,glslang::EShTargetVulkan_1_0);
		Shader.setEnvTarget(glslang::EShTargetSpv,glslang::EShTargetSpv_1_0);
		// Loose uniforms are GL's, relaxed rules put them in a block.
		Shader.setEnvInputVulkanRulesRelaxed();
		Shader.setAutoMapLocations(true);
		Shader.setAutoMapBindings(true);
		if( !Shader.parse(GetDefaultResources(),310,EEsProfile,false,false,Messages) )
		{
			Fail(Result,Stage == MSS_Vertex ? "Vertex GLSL" : "Fragment GLSL",Shader.getInfoLog());
			return false;
		}
		Program.addShader(&Shader);
	}
	if( !Program.link(Messages) || !Program.mapIO() )
	{
		Fail(Result,"GLSL link",Program.getInfoLog());
		return false;
	}
	for( int Stage=0; Stage<MSS_Max; Stage++ )
	{
		std::vector<unsigned> SPIRV;
		glslang::SpvOptions Options;
		Options.disableOptimizer = true;
		glslang::GlslangToSpv(*Program.getIntermediate(Languages[Stage]),SPIRV,&Options);
		if( !ToMSL(SPIRV,(EMetalShaderStage)Stage,Attributes,NumAttributes,FragmentOutputs,FlipY,Result) )
		{
			MetalFreeShaderResult(Result);
			return false;
		}
	}
	return true;
}

void MetalFreeShaderResult(FMetalShaderResult* Result)
{
	for( int Stage=0; Stage<MSS_Max; Stage++ )
	{
		free(Result->Source[Stage]);
		Result->Source[Stage] = nullptr;
	}
}
