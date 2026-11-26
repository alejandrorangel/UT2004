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

// Bumped whenever MetalShader writes different MSL for the same GLSL, so older cache files are not read.
#define METAL_TRANSLATION_VERSION "MetalShader 5"

static QWORD HashText(QWORD Hash,const ANSICHAR* Text)
{
	for( ; *Text; Text++ )
		Hash = (Hash ^ (BYTE)*Text) * 0x100000001B3ull;
	return Hash;
}

FMetalProgramEntry* UMetalRenderDevice::BuildProgram(const TArray<BYTE>& Key,INT KeyNum,UBOOL Instanced,UBOOL Velocity,const FString& Fragment,UMaterial* Material)
{
	guard(UMetalRenderDevice::BuildProgram);

	FMetalProgramEntry* Entry = new FMetalProgramEntry;
	Entry->Key.Add(KeyNum);
	appMemcpy(&Entry->Key(0),&Key(0),KeyNum);
	Entry->LayoutRead = 0;
	Entry->UniformSize = 0;
	for( INT i=0; i<MU_Max; i++ )
		Entry->Uniforms[i] = INDEX_NONE;

	// The shader is ANSI already, assembled without TCHAR conversions.
	static const ANSICHAR* Headers[4] = { "#version 300 es\n", "#version 300 es\n#define INSTANCED\n", "#version 300 es\n#define VELOCITY\n", "#version 300 es\n#define VELOCITY\n#define INSTANCED\n" };
	const ANSICHAR* Header = Headers[(Instanced ? 1 : 0) | (Velocity ? 2 : 0)];
	TArray<ANSICHAR> VertexText;
	VertexText.Add(strlen(Header) + strlen(GLSLVertexShader) + 1);
	strcpy(&VertexText(0),Header);
	strcat(&VertexText(0),GLSLVertexShader);
	TArray<ANSICHAR> FragmentText = ToAnsi(Fragment);
	const ANSICHAR* Version = "#version 300 es\n";
	if( Velocity && FragmentText.Num() > (INT)strlen(Version) && strncmp(&FragmentText(0),Version,strlen(Version)) == 0 )
	{
		const ANSICHAR* Define = "#define VELOCITY\n";
		FragmentText.Insert(strlen(Version),strlen(Define));
		appMemcpy(&FragmentText(strlen(Version)),Define,strlen(Define));
	}

	// FragColor, Reflection, Albedo and Velocity. Only the world has targets for the last three, others drop them.
	const UINT Outputs = 15;
	QWORD Hash = HashText(HashText(HashText(0xCBF29CE484222325ull,METAL_TRANSLATION_VERSION),&VertexText(0)),&FragmentText(0));
	Hash = (Hash ^ Outputs) * 0x100000001B3ull;
	FString File = ShaderCacheDirectory.Len() ? ShaderCacheDirectory * FString::Printf(TEXT("%08X%08X.msl"),(DWORD)(Hash >> 32),(DWORD)Hash) : FString();
	Entry->Program = MetalStartProgram(Backend,&VertexText(0),&FragmentText(0),AttributeNames,MA_Max,Outputs,false,File.Len() ? appToAnsi(*File) : NULL);
	// Materials that share a program are named by the first that needed it.
	MetalSetProgramLabel(Entry->Program,appToAnsi(*FString::Printf(TEXT("%s%s"),Material ? Material->GetPathName() : TEXT("None"),Instanced ? TEXT(" (instanced)") : TEXT(""))));
	return Entry;

	unguard;
}

void UMetalRenderDevice::StartPostProgram(FMetalPostProgram& Program,const ANSICHAR* Name,const ANSICHAR* Fragment,UBOOL Direct)
{
	Program.Name = Name;
	for( INT Flip=1; Flip>=(Direct ? 0 : 1); Flip-- )
	{
		QWORD Hash = HashText(HashText(HashText(0xCBF29CE484222325ull,METAL_TRANSLATION_VERSION),GLSLFullscreenVertexShader),Fragment);
		Hash = (Hash ^ (Flip ? 'F' : 'D')) * 0x100000001B3ull;
		FString File = ShaderCacheDirectory.Len() ? ShaderCacheDirectory * FString::Printf(TEXT("%08X%08X.msl"),(DWORD)(Hash >> 32),(DWORD)Hash) : FString();
		// Metal stores what it draws top down, flipping the output keeps the textures between passes bottom up like GL's.
		FMetalProgram*& Out = Flip ? Program.Program : Program.Direct;
		Out = MetalStartProgram(Backend,GLSLFullscreenVertexShader,Fragment,NULL,0,1,Flip != 0,File.Len() ? appToAnsi(*File) : NULL);
		MetalSetProgramLabel(Out,Name);
	}
}

void FMetalPostProgram::Set(const ANSICHAR* Name,const void* Data,INT Size)
{
	if( !Program || MetalProgramReady(Program,0) != 1 )
		return;
	const FMetalShaderResult* Layout = MetalProgramLayout(Program);
	// Post shaders keep their uniforms to the fragment stage.
	if( Uniforms.Num() < Layout->UniformSize[MSS_Fragment] )
		Uniforms.AddZeroed(Layout->UniformSize[MSS_Fragment] - Uniforms.Num());
	for( INT i=0; i<Layout->NumUniforms[MSS_Fragment]; i++ )
	{
		const FMetalShaderUniform& U = Layout->Uniforms[MSS_Fragment][i];
		if( strcmp(U.Name,Name) == 0 && U.Offset + Min(Size,U.Size) <= Uniforms.Num() )
			appMemcpy(&Uniforms(U.Offset),Data,Min(Size,U.Size));
	}
}

INT FMetalPostProgram::Slot(const ANSICHAR* Name)
{
	if( !Program || MetalProgramReady(Program,0) != 1 )
		return INDEX_NONE;
	const FMetalShaderResult* Layout = MetalProgramLayout(Program);
	for( INT i=0; i<Layout->NumTextures; i++ )
		if( strcmp(Layout->Textures[i],Name) == 0 )
			return i;
	return INDEX_NONE;
}

UBOOL UMetalRenderDevice::ProgramReady(FMetalProgramEntry* Entry,UBOOL Wait)
{
	INT Status = MetalProgramReady(Entry->Program,Wait != 0);
	if( Status < 0 && !Entry->LayoutRead )
	{
		Entry->LayoutRead = 1;
		debugf(NAME_Warning,TEXT("MetalDrv: Shader build failed: %s"),appFromAnsi(MetalProgramError(Entry->Program)));
	}
	if( Status != 1 )
		return 0;
	if( Entry->LayoutRead )
		return 1;

	// glslang lays the loose uniforms out once for both stages, so either stage's list has all of them.
	const FMetalShaderResult* Layout = MetalProgramLayout(Entry->Program);
	static const ANSICHAR* Names[] = { "LocalToWorld", "NormalToWorld", "WorldToLightmap", "InstanceRange", "Wind", "AlphaRef", "Probe", "SampleCount", "PrevLocalToWorld" };
	for( INT Stage=0; Stage<MSS_Max; Stage++ )
	{
		Entry->UniformSize = Max(Entry->UniformSize,Layout->UniformSize[Stage]);
		for( INT i=0; i<Layout->NumUniforms[Stage]; i++ )
		{
			const FMetalShaderUniform& U = Layout->Uniforms[Stage][i];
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
	Entry->LayoutRead = 1;
	return 1;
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
	// Programs carry the motion for the temporal scaler only while it is on, writing it cost the world a sixth.
	UBOOL Velocity = RenDev->TemporalActive;
	if( Key.Num() <= KeyNum )
		Key.Add(KeyNum + 1 - Key.Num());
	Key(KeyNum++) = Velocity ? 1 : 0;

	// FNV-1a a word at a time, the bytewise CRC took a quarter of this function.
	DWORD Hash = 2166136261u;
	INT i = 0;
	for( ; i + 4 <= KeyNum; i += 4 )
	{
		DWORD Word;
		appMemcpy(&Word,&Key(i),4);
		Hash = (Hash ^ Word) * 16777619u;
	}
	for( ; i < KeyNum; i++ )
		Hash = (Hash ^ Key(i)) * 16777619u;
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
	FMetalProgramEntry* Entry = RenDev->BuildProgram(Key,KeyNum,CurrentState->Instanced,Velocity,Fragment,Material);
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
