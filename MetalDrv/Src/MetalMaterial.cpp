// The Metal side of the materials, as OpenGLMaterial.cpp: GLSLMaterial compiles each one into a GLSL
// program, MetalShader translates it with the shared vertex shader to MSL, and the result is cached by its key.

#include "MetalDrv.h"

void FMetalMaterialState::Reset()
{
	FGLSLMaterialState::Reset();
	Program = NULL;
}

static const char* const AttributeNames[MA_Max] =
{
	"aPosition", "aNormal", "aDiffuse", "aSpecular",
	"aTexCoord0", "aTexCoord1", "aTexCoord2", "aTexCoord3", "aTexCoord4", "aTexCoord5", "aTexCoord6", "aTexCoord7",
	"aInstance0", "aInstance1", "aInstance2", "aInstance3",
};

static TArray<ANSICHAR> ToAnsi(const FString& Source)
{
	TArray<ANSICHAR> Result;
	Result.Add(Source.Len() + 1);
	for( INT i=0; i<Source.Len(); i++ )
		Result(i) = (ANSICHAR)(*Source)[i];
	Result(Source.Len()) = 0;
	return Result;
}

FMetalProgramEntry* UMetalRenderDevice::BuildProgram(const TArray<BYTE>& Key,INT KeyNum,UBOOL Instanced,const FString& Fragment)
{
	guard(UMetalRenderDevice::BuildProgram);

	FMetalProgramEntry* Entry = new FMetalProgramEntry;
	Entry->Key.Add(KeyNum);
	appMemcpy(&Entry->Key(0),&Key(0),KeyNum);
	Entry->Program = NULL;
	Entry->UniformSize = 0;
	for( INT i=0; i<MU_Max; i++ )
		Entry->Uniforms[i] = INDEX_NONE;

	// Only the colour is drawn until the world framebuffer has the reflection and albedo targets.
	// The shader is ANSI already, assembled without TCHAR conversions.
	const ANSICHAR* Header = Instanced ? "#version 300 es\n#define INSTANCED\n" : "#version 300 es\n";
	TArray<ANSICHAR> VertexText;
	VertexText.Add(strlen(Header) + strlen(GLSLVertexShader) + 1);
	strcpy(&VertexText(0),Header);
	strcat(&VertexText(0),GLSLVertexShader);
	TArray<ANSICHAR> FragmentText = ToAnsi(Fragment);
	FMetalShaderResult* Result = new FMetalShaderResult;
	if( !MetalTranslateShaders(&VertexText(0),&FragmentText(0),AttributeNames,MA_Max,1,Result) )
	{
		debugf(NAME_Warning,TEXT("MetalDrv: Shader translation failed: %s"),appFromAnsi(Result->Error));
		delete Result;
		return Entry;
	}
	ANSICHAR Error[4096] = "";
	Entry->Program = MetalCreateProgram(Backend,Result->Source[MSS_Vertex],Result->Source[MSS_Fragment],Error,sizeof(Error));
	if( !Entry->Program )
		debugf(NAME_Warning,TEXT("MetalDrv: Shader compile failed: %s"),appFromAnsi(Error));

	// glslang lays the loose uniforms out once for both stages, so either stage's list has all of them.
	static const ANSICHAR* Names[] = { "LocalToWorld", "NormalToWorld", "WorldToLightmap", "InstanceRange", "Wind", "AlphaRef", "Probe" };
	for( INT Stage=0; Stage<MSS_Max; Stage++ )
	{
		Entry->UniformSize = Max(Entry->UniformSize,Result->UniformSize[Stage]);
		for( INT i=0; i<Result->NumUniforms[Stage]; i++ )
		{
			const FMetalShaderUniform& U = Result->Uniforms[Stage][i];
			INT Slot = INDEX_NONE;
			for( INT n=0; n<ARRAY_COUNT(Names); n++ )
				if( strcmp(U.Name,Names[n]) == 0 )
					Slot = n;
			if( (U.Name[0] == 'm' || U.Name[0] == 'c') && U.Name[1] >= '0' && U.Name[1] <= '9' && !U.Name[2] )
				Slot = (U.Name[0] == 'm' ? MU_Matrix0 : MU_Constant0) + (U.Name[1] - '0');
			if( Slot != INDEX_NONE )
				Entry->Uniforms[Slot] = U.Offset;
		}
	}
	MetalFreeShaderResult(Result);
	delete Result;
	return Entry;

	unguard;
}

UBOOL FMetalRenderInterface::CompileMaterial(UMaterial* Material,FString* ErrorString,UMaterial** ErrorMaterial)
{
	guard(FMetalRenderInterface::CompileMaterial);

	FMetalMaterialState& State = CurrentState->Material;
	FGLSLMaterialInput Input;
	Input.Viewport				= Viewport;
	Input.WorldToCamera			= CurrentState->WorldToCamera;
	Input.Lightmap				= CurrentState->Lightmap;
	Input.UseStaticLighting		= CurrentState->UseStaticLighting;
	Input.UseDynamicLighting	= CurrentState->UseDynamicLighting;
	Input.LightingOnly			= CurrentState->LightingOnly;
	Input.Instanced				= CurrentState->Instanced;
	Input.HeatKinds				= RenDev->HeatHaze ? &RenDev->HeatKinds : NULL;
	// Kept across calls, this runs for every draw.
	static TArray<BYTE> Key;
	State.Program = NULL;
	INT KeyNum = GLSLCompileMaterial(*this,Input,Material,State,Key,ErrorString,ErrorMaterial);
	if( !KeyNum )
		return 0;

	DWORD Hash = appMemCrc(&Key(0),KeyNum);
	FMetalProgramEntry** Same = RenDev->Programs.Find(Hash);
	for( FMetalProgramEntry* Candidate = Same ? *Same : NULL; Candidate; Candidate = Candidate->NextSameHash )
	{
		if( Candidate->Key.Num() == KeyNum && appMemcmp(&Candidate->Key(0),&Key(0),KeyNum) == 0 )
		{
			State.Program = Candidate;
			return 1;
		}
	}

	FString Fragment = GLSLFragmentSource(*this,Input,Material,State);
	FMetalProgramEntry* Entry = RenDev->BuildProgram(Key,KeyNum,CurrentState->Instanced,Fragment);
	Entry->NextSameHash = Same ? *Same : NULL;
	RenDev->Programs.Set(Hash,Entry);
	State.Program = Entry;
	return 1;

	unguard;
}

void FMetalRenderInterface::SetMaterial(UMaterial* Material,FString* ErrorString,UMaterial** ErrorMaterial,INT* NumPasses)
{
	guard(FMetalRenderInterface::SetMaterial);

	UMaterial* DefaultMaterial = Cast<UMaterial>(UMaterial::StaticClass()->GetDefaultObject())->DefaultMaterial;
	if( !Material || PrecacheMode == PRECACHE_VertexBuffers )
		Material = DefaultMaterial;

	Material->PreSetMaterial(Viewport->Actor ? Viewport->Actor->Level->TimeSeconds : 0.f);
	FString Reason;
	if( !ErrorString )
		ErrorString = &Reason;
	if( !CompileMaterial(Material,ErrorString,ErrorMaterial) )
	{
		// Content the fixed function drivers could not render may name a chain of fallbacks.
		UBOOL Compiled = 0;
		UMaterial* Fallback = Material->FallbackMaterial;
		for( INT i=0; i<8 && Fallback && !Compiled; i++, Fallback=Fallback->FallbackMaterial )
			Compiled = CompileMaterial(Fallback,NULL,NULL);
		if( !Compiled )
		{
			// This runs for every draw, so a material is reported once.
			static TArray<FString> Reported;
			FString Name = Material->GetPathName();
			if( Reported.FindItemIndex(Name)==INDEX_NONE )
			{
				new(Reported)FString(Name);
				debugf(NAME_Warning,TEXT("MetalDrv: %s is not renderable: %s"),Material->GetFullName(),**ErrorString);
			}
			CompileMaterial(DefaultMaterial,NULL,NULL);
		}
	}

	if( NumPasses )
		*NumPasses = 1;

	unguard;
}
