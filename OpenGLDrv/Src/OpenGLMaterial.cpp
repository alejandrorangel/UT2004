// The GL side of the materials: GLSLMaterial compiles each one into a fragment program, which is
// linked here with the shared vertex shader and cached by its key.

#include "OpenGLDrv.h"

void FOpenGLMaterialState::Reset()
{
	FGLSLMaterialState::Reset();
	Program = NULL;
}

static TArray<ANSICHAR> ToAnsi(const FString& Source)
{
	TArray<ANSICHAR> Result;
	Result.Add(Source.Len() + 1);
	for( INT i=0; i<Source.Len(); i++ )
		Result(i) = (ANSICHAR)(*Source)[i];
	Result(Source.Len()) = 0;
	return Result;
}

UBOOL FOpenGLRenderInterface::CompileMaterial(UMaterial* Material,FString* ErrorString,UMaterial** ErrorMaterial)
{
	guard(FOpenGLRenderInterface::CompileMaterial);

	FOpenGLMaterialState& State = CurrentState->Material;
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
	FOpenGLProgram** Same = RenDev->Programs.Find(Hash);
	for( FOpenGLProgram* Candidate = Same ? *Same : NULL; Candidate; Candidate = Candidate->NextSameHash )
	{
		if( Candidate->Key.Num() == KeyNum && appMemcmp(&Candidate->Key(0),&Key(0),KeyNum) == 0 )
		{
			State.Program = Candidate;
			return 1;
		}
	}

	FString Fragment = GLSLFragmentSource(*this,Input,Material,State);
	FOpenGLProgram* Program = new FOpenGLProgram;
	Program->Key.Add(KeyNum);
	appMemcpy(&Program->Key(0),&Key(0),KeyNum);
	// No real value has this pattern, so the first draw sends everything.
	appMemset(&Program->SentLocalToWorld,0xff,sizeof(Program->SentLocalToWorld));
	appMemset(Program->SentMatrices,0xff,sizeof(Program->SentMatrices));
	appMemset(Program->SentConstants,0xff,sizeof(Program->SentConstants));
	appMemset(&Program->SentAlphaRef,0xff,sizeof(Program->SentAlphaRef));
	Program->Layouts = Program->SavedLayouts = 0;
	TArray<ANSICHAR> Source = ToAnsi(Fragment);
	if( !RenDev->LoadProgram(Program,CurrentState->Instanced,&Source(0)) )
		Program->Program = RenDev->StartProgram(CurrentState->Instanced ? RenDev->InstancedVertexShaderObject : RenDev->VertexShaderObject,&Source(0),Program->FragmentShader);
	Program->Pending = 1;
	Program->NextSameHash = Same ? *Same : NULL;
	RenDev->Programs.Set(Hash,Program);
	State.Program = Program;
	return 1;

	unguard;
}

UBOOL UOpenGLRenderDevice::ProgramReady(FOpenGLProgram* P,UBOOL Wait)
{
	if( !P->Pending )
		return 1;
	if( ParallelCompile && !Wait )
	{
		GLint Done = 0;
		glGetProgramiv(P->Program,GL_COMPLETION_STATUS_KHR,&Done);
		if( !Done )
			return 0;
	}
	P->Pending = 0;
	P->Program = FinishProgram(P->Program,P->FragmentShader);
	if( !P->Program )
		return 1;

	P->LocalToWorld		= glGetUniformLocation(P->Program,"LocalToWorld");
	P->NormalToWorld	= glGetUniformLocation(P->Program,"NormalToWorld");
	P->WorldToLightmap	= glGetUniformLocation(P->Program,"WorldToLightmap");
	P->InstanceRange	= glGetUniformLocation(P->Program,"InstanceRange");
	P->Wind				= glGetUniformLocation(P->Program,"Wind");
	P->AlphaRef			= glGetUniformLocation(P->Program,"AlphaRef");
	P->Probe			= glGetUniformLocation(P->Program,"Probe");
	UseProgram(P->Program);
	ANSICHAR Name[8];
	// Samplers the program lacks have location -1, which glUniform ignores.
	for( INT i=0; i<OGL_MAX_TEXTURES; i++ )
	{
		sprintf(Name,"s%i",i);
		glUniform1i(glGetUniformLocation(P->Program,Name),i);
	}
	for( INT i=0; i<OGL_MAX_MATRICES; i++ )
	{
		sprintf(Name,"m%i",i);
		P->Matrices[i] = glGetUniformLocation(P->Program,Name);
	}
	for( INT i=0; i<OGL_MAX_CONSTANTS; i++ )
	{
		sprintf(Name,"c%i",i);
		P->Constants[i] = glGetUniformLocation(P->Program,Name);
	}
	return 1;
}

void FOpenGLRenderInterface::SetMaterial(UMaterial* Material,FString* ErrorString,UMaterial** ErrorMaterial,INT* NumPasses)
{
	guard(FOpenGLRenderInterface::SetMaterial);

	UMaterial* DefaultMaterial = Cast<UMaterial>(UMaterial::StaticClass()->GetDefaultObject())->DefaultMaterial;
	if( !Material || PrecacheMode == PRECACHE_VertexBuffers )
		Material = DefaultMaterial;

	if( GIsEditor )
	{
		TArray<UMaterial*> History;
		if( !Material->CheckCircularReferences(History) )
		{
			if( ErrorMaterial && History.Num() )
				*ErrorMaterial = History.Last();
			if( ErrorString && History.Num() )
				*ErrorString = FString::Printf(TEXT("Circular material reference in %s"),History.Last()->GetName());
			Material = DefaultMaterial;
		}
	}

	Material->PreSetMaterial(Viewport->Actor ? Viewport->Actor->Level->TimeSeconds : 0.f);
	FString Reason;
	if( !ErrorString )
		ErrorString = &Reason;
	if( !CompileMaterial(Material,ErrorString,ErrorMaterial) )
	{
		// Content the fixed function drivers could not render may name a chain of fallbacks. Only the
		// editor rejects circular chains.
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
				debugf(NAME_Warning,TEXT("OpenGLDrv: %s is not renderable: %s"),Material->GetFullName(),**ErrorString);
			}
			CompileMaterial(DefaultMaterial,NULL,NULL);
		}
	}

	if( NumPasses )
		*NumPasses = 1;

	unguard;
}
