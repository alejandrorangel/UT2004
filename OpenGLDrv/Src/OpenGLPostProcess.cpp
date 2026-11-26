// Post processing of the world: screen space reflections, ambient occlusion and contact shadows from
// depth, global illumination, volumetric fog, depth of field, gamma and film grain. The HUD draws over
// the result unchanged.

#include "OpenGLDrv.h"

UBOOL UOpenGLRenderDevice::InitPostProcess(GLuint VertexShader)
{
	CopyProgram			= CompileProgram(VertexShader,GLSLCopyFragmentShader);
	OcclusionProgram	= CompileProgram(VertexShader,GLSLOcclusionFragmentShader);
	CompositeProgram	= CompileProgram(VertexShader,GLSLCompositeFragmentShader);
	DepthOfFieldProgram	= CompileProgram(VertexShader,GLSLDepthOfFieldFragmentShader);
	VolumetricProgram	= CompileProgram(VertexShader,GLSLVolumetricFragmentShader);
	ResolveProgram		= CompileProgram(VertexShader,GLSLResolveFragmentShader);
	OverlayProgram		= CompileProgram(VertexShader,GLSLOverlayFragmentShader);
	IndirectProgram		= CompileProgram(VertexShader,GLSLIndirectFragmentShader);
	OcclusionResolveProgram	= CompileProgram(VertexShader,GLSLOcclusionResolveFragmentShader);

	GLuint Programs[] = { CopyProgram, OcclusionProgram, OcclusionResolveProgram, CompositeProgram, DepthOfFieldProgram, VolumetricProgram, ResolveProgram, OverlayProgram, IndirectProgram };
	for( INT i=0; i<ARRAY_COUNT(Programs); i++ )
	{
		if( !Programs[i] )
			return 0;
		// The units DrawFullscreen binds, samplers a program lacks have no location and are skipped.
		glUseProgram(Programs[i]);
		glUniform1i(glGetUniformLocation(Programs[i],"Frame"),0);
		glUniform1i(glGetUniformLocation(Programs[i],"Occlusion"),1);
		glUniform1i(glGetUniformLocation(Programs[i],"Depth"),2);
		glUniform1i(glGetUniformLocation(Programs[i],"Reflection"),3);
		glUniform1i(glGetUniformLocation(Programs[i],"Scattering"),4);
		glUniform1i(glGetUniformLocation(Programs[i],"Indirect"),5);
		glUniform1i(glGetUniformLocation(Programs[i],"Albedo"),6);
		glUniform1i(glGetUniformLocation(Programs[i],"SunMap"),1);
		glUniform1i(glGetUniformLocation(Programs[i],"History"),1);
	}
	return 1;
}

void UOpenGLRenderDevice::PostProcess(UBOOL ViewValid,const FMatrix& CameraToScreen,const FPlane& Light,FLOAT Gamma,FLOAT FocusDistance,const FOpenGLFogLights* Fog,const FPlane* Blasts)
{
	FPlane	Proj(1.f / CameraToScreen.M[0][0],1.f / CameraToScreen.M[1][1],CameraToScreen.M[2][2],CameraToScreen.M[3][2]);
	UBOOL	DepthPasses = ViewValid && (AmbientOcclusion || ContactShadows),
			Reflections = ViewValid && ScreenSpaceReflections,
			Bounce = ViewValid && GlobalIllumination;
	FMatrix	WorldToCamera = RenderInterface.ViewWorldToCamera,
			Reproject = WorldToCamera.Inverse() * PrevWorldToCamera;
	// Ten bits would clip bright glows, and the history would leave dim haze stuck a few steps off.
	GLenum	HalfFormat = SupportsFloatTargets ? GL_R11F_G11F_B10F : GL_RGB10_A2;
	FVector	Up = WorldToCamera.TransformNormal(FVector(0,0,1)).SafeNormal();
	FPlane	ViewFog = RenderInterface.ViewFog;
	ViewFog.W = VolumetricFog ? 1.f : 0.f;

	GLuint OcclusionTexture = World.Texture;
	if( DepthPasses )
	{
		CreateFramebuffer(Occlusion,(World.Width + 1) / 2,(World.Height + 1) / 2,0,GL_RG8,0);
		UseProgram(OcclusionProgram);
		glUniform4fv(glGetUniformLocation(OcclusionProgram,"Proj"),1,&Proj.X);
		glUniform4fv(glGetUniformLocation(OcclusionProgram,"Light"),1,&Light.X);
		glUniform2f(glGetUniformLocation(OcclusionProgram,"Strength"),AmbientOcclusion ? 1.f : 0.f,ContactShadows ? 0.6f : 0.f);
		glUniform1f(glGetUniformLocation(OcclusionProgram,"FrameIndex"),(FLOAT)(FrameCount & 1023));
		DrawFullscreen(OcclusionProgram,Occlusion.Framebuffer,Occlusion.Width,Occlusion.Height,0,0,World.DepthTexture);
		OcclusionTexture = Accumulate(OcclusionResolveProgram,Occlusion,OcclusionHistory,OcclusionHistoryValid,GL_RGBA8,Proj,Reproject);
	}
	else
		OcclusionHistoryValid = 0;

	GLuint IndirectTexture = World.Texture;
	if( Bounce )
	{
		CreateFramebuffer(Indirect,(World.Width + 1) / 2,(World.Height + 1) / 2,0,HalfFormat,0);
		UseProgram(IndirectProgram);
		glUniform4fv(glGetUniformLocation(IndirectProgram,"Proj"),1,&Proj.X);
		glUniform1f(glGetUniformLocation(IndirectProgram,"FrameIndex"),(FLOAT)(FrameCount & 1023));
		glUniform3fv(glGetUniformLocation(IndirectProgram,"Up"),1,&Up.X);
		glUniform4fv(glGetUniformLocation(IndirectProgram,"Fog"),1,&ViewFog.X);
		glUniform3fv(glGetUniformLocation(IndirectProgram,"FogColor"),1,&RenderInterface.ViewFogColor.X);
		DrawFullscreen(IndirectProgram,Indirect.Framebuffer,Indirect.Width,Indirect.Height,World.Texture,0,World.DepthTexture);
		IndirectTexture = Accumulate(ResolveProgram,Indirect,IndirectHistory,IndirectHistoryValid,HalfFormat,Proj,Reproject);
	}
	else
		IndirectHistoryValid = 0;

	if( Fog )
	{
		static const ANSICHAR* Names[] = { "Sun", "SunColor", "SunU", "SunV", "SunAxis", "Fog" };
		CreateFramebuffer(Scattering,(World.Width + 1) / 2,(World.Height + 1) / 2,0,HalfFormat,0);
		UseProgram(VolumetricProgram);
		glUniform4fv(glGetUniformLocation(VolumetricProgram,"Proj"),1,&Proj.X);
		glUniform1i(glGetUniformLocation(VolumetricProgram,"NumLights"),Fog->NumLights);
		glUniform1f(glGetUniformLocation(VolumetricProgram,"FrameIndex"),(FLOAT)(FrameCount & 1023));
		glUniformMatrix4fv(glGetUniformLocation(VolumetricProgram,"View"),1,GL_FALSE,&WorldToCamera.M[0][0]);
		glUniform4fv(glGetUniformLocation(VolumetricProgram,"LightPosition"),FOG_LIGHTS,&Fog->Position[0].X);
		glUniform4fv(glGetUniformLocation(VolumetricProgram,"LightColor"),FOG_LIGHTS,&Fog->Color[0].X);
		glUniform4fv(glGetUniformLocation(VolumetricProgram,"LightSpot"),FOG_LIGHTS,&Fog->Spot[0].X);
		for( INT i=0; i<ARRAY_COUNT(Names); i++ )
			glUniform4fv(glGetUniformLocation(VolumetricProgram,Names[i]),1,&(&Fog->Sun)[i].X);
		DrawFullscreen(VolumetricProgram,Scattering.Framebuffer,Scattering.Width,Scattering.Height,ShadowAtlas,SunShadow,World.DepthTexture);
	}
	else
		ScatterHistoryValid = 0;
	GLuint ScatterTexture = Fog ? Accumulate(ResolveProgram,Scattering,ScatterHistory,ScatterHistoryValid,HalfFormat,Proj,Reproject) : World.Texture;
	FrameViewValid = ViewValid;

	// A thin lens in front of a 24 mm high frame at f/1.4, which at this wide view blurs only gently.
	// The circle of confusion is limited to 1% of the height. A unit is 1.905 cm. Focusing closer than
	// twice the focal length would leave no image.
	UBOOL	Defocus = FocusDistance > 0.f;
	FLOAT	FocalLength = 12.f / Proj.Y,
			FocusMM = Max(FocusDistance * 19.05f,FocalLength * 2.f);
	FVector	Lens(Defocus ? Square(FocalLength) / 1.4f / (FocusMM - FocalLength) / 24.f * World.Height : 0.f,FocusDistance,0.01f * World.Height);
	FPlane	Params(1.f / Max(Gamma,0.1f),DepthPasses ? 1.f : 0.f,Bounce ? 1.f : 0.f,Reflections ? 1.f : 0.f);
	DWORD	Seed = FrameCount++;

	// Disabled inputs still get a valid texture, their weight is zero.
	UseProgram(CompositeProgram);
	glUniform4fv(glGetUniformLocation(CompositeProgram,"Proj"),1,&Proj.X);
	glUniform4fv(glGetUniformLocation(CompositeProgram,"Params"),1,&Params.X);
	glUniform3fv(glGetUniformLocation(CompositeProgram,"Focus"),1,&Lens.X);
	glUniform1ui(glGetUniformLocation(CompositeProgram,"Seed"),Seed);
	glUniform1f(glGetUniformLocation(CompositeProgram,"Volumetric"),Fog ? 1.f : 0.f);
	glUniform3fv(glGetUniformLocation(CompositeProgram,"Up"),1,&Up.X);
	glUniform4fv(glGetUniformLocation(CompositeProgram,"Fog"),1,&ViewFog.X);
	glUniform3fv(glGetUniformLocation(CompositeProgram,"FogColor"),1,&RenderInterface.ViewFogColor.X);
	// The time wraps so the waves keep their precision, a jump every quarter hour goes unseen.
	glUniform2f(glGetUniformLocation(CompositeProgram,"Haze"),ViewValid && HeatHaze ? 1.f : 0.f,(FLOAT)fmod(appSeconds(),1024.0));
	glUniform4fv(glGetUniformLocation(CompositeProgram,"Blasts"),2 * HEAT_BLASTS,&Blasts[0].X);
	glUniformMatrix4fv(glGetUniformLocation(CompositeProgram,"Reproject"),1,GL_FALSE,&Reproject.M[0][0]);
	glUniform4fv(glGetUniformLocation(CompositeProgram,"PrevProj"),1,&PrevProj.X);
	glUniform1f(glGetUniformLocation(CompositeProgram,"Motion"),MotionBlur && ViewValid && PrevViewValid ? 0.5f : 0.f);
	if( Defocus )
		CreateFramebuffer(Focus,World.Width,World.Height,0,GL_RGBA8,0);
	FOpenGLFramebuffer& Target = Defocus ? Focus : Scene;
	DrawFullscreen(CompositeProgram,Target.DrawFramebuffer(),Target.Width,Target.Height,World.Texture,
		OcclusionTexture,World.DepthTexture,0,World.ExtraTextures[EXTRA_Reflection],ScatterTexture,
		IndirectTexture,World.ExtraTextures[EXTRA_Albedo]);
	if( ViewValid )
	{
		PrevWorldToCamera	= WorldToCamera;
		PrevProj			= Proj;
	}

	if( Defocus )
	{
		UseProgram(DepthOfFieldProgram);
		glUniform4fv(glGetUniformLocation(DepthOfFieldProgram,"Params"),1,&Params.X);
		glUniform3fv(glGetUniformLocation(DepthOfFieldProgram,"Focus"),1,&Lens.X);
		glUniform1ui(glGetUniformLocation(DepthOfFieldProgram,"Seed"),Seed);
		DrawFullscreen(DepthOfFieldProgram,Scene.DrawFramebuffer(),Scene.Width,Scene.Height,Focus.Texture,0,World.DepthTexture);
	}
}

GLuint UOpenGLRenderDevice::Accumulate(GLuint Program,FOpenGLFramebuffer& Input,FOpenGLFramebuffer History[2],UBOOL& Valid,GLenum Format,const FPlane& Proj,const FMatrix& Reproject)
{
	FOpenGLFramebuffer &Resolved = History[FrameCount & 1], &Previous = History[~FrameCount & 1];
	for( INT i=0; i<2; i++ )
		if( History[i].Width != Input.Width || History[i].Height != Input.Height )
		{
			CreateFramebuffer(History[i],Input.Width,Input.Height,0,Format,0);
			Valid = 0;
		}
	UseProgram(Program);
	glUniform4fv(glGetUniformLocation(Program,"Proj"),1,&Proj.X);
	glUniform4fv(glGetUniformLocation(Program,"PrevProj"),1,&PrevProj.X);
	glUniformMatrix4fv(glGetUniformLocation(Program,"Reproject"),1,GL_FALSE,&Reproject.M[0][0]);
	glUniform1f(glGetUniformLocation(Program,"HistoryWeight"),Valid ? 0.9f : 0.f);
	DrawFullscreen(Program,Resolved.Framebuffer,Resolved.Width,Resolved.Height,Input.Texture,Previous.Texture,World.DepthTexture);
	Valid = 1;
	return Resolved.Texture;
}

// Minigun shells and the like only pop, and gibs and debris carry the word without any blast.
// Of the shock rifle only the combo blasts, its beam and ball hits are named explosions too.
static FLOAT BlastRadius(UClass* ActorClass)
{
	UBOOL Blast = 0;
	for( UClass* Class=ActorClass; Class && !Blast; Class=Class->GetSuperClass() )
		Blast = appStrstr(Class->GetName(),TEXT("Explosion")) || appStrstr(Class->GetName(),TEXT("VehDeath")) || appStrstr(Class->GetName(),TEXT("ShockCombo")) || appStrstr(Class->GetName(),TEXT("TankHitRock")) || appStrstr(Class->GetName(),TEXT("PRVCombo"));
	const TCHAR* Name = ActorClass->GetName();
	if( !Blast || appStrstr(Name,TEXT("Blood")) || appStrstr(Name,TEXT("Crap")) || (appStrstr(Name,TEXT("Shock")) && !appStrstr(Name,TEXT("ShockCombo"))) )
		return 0.f;
	if( appStrstr(Name,TEXT("Small")) )
		return 50.f;
	if( appStrstr(Name,TEXT("TankHitRock")) )
		return 1000.f;
	if( appStrstr(Name,TEXT("Redeemer")) )
		return 2500.f;
	return 300.f;
}

// Explosions are told by their class names, several effects of one explosion make one wave.
void FOpenGLRenderInterface::PickBlasts(FPlane* Out)
{
	const FLOAT	Duration = 0.45f;
	ULevel*		Level = Viewport->Actor ? Viewport->Actor->XLevel : NULL;
	if( !Level )
		return;
	FLOAT Now = Viewport->Actor->Level->TimeSeconds;
	UBOOL Seen[ARRAY_COUNT(Blasts)];
	appMemzero(Seen,sizeof(Seen));
	// Another level counts its time from zero again.
	for( INT j=0; j<ARRAY_COUNT(Blasts); j++ )
		if( Blasts[j].Start > Now )
			appMemzero(&Blasts[j],sizeof(FBlast));

	for( INT i=Level->iFirstDynamicActor; i<Level->Actors.Num(); i++ )
	{
		AActor* Actor = Level->Actors(i);
		if( !Actor || Actor->bDeleteMe || Actor->bNoDelete )
			continue;
		FName	ClassName = Actor->GetClass()->GetFName();
		FLOAT*	Known = RenDev->BlastRadii.Find(ClassName);
		FLOAT	Radius = Known ? *Known : RenDev->BlastRadii.Set(ClassName,BlastRadius(Actor->GetClass()));
		if( !Radius )
			continue;

		INT Slot = INDEX_NONE, Oldest = 0;
		for( INT j=0; j<ARRAY_COUNT(Blasts); j++ )
		{
			FBlast& B = Blasts[j];
			if( B.Actor == Actor )
				Slot = j;
			// A slot whose actor lives must stay, or the actor would start another wave.
			if( (B.Actor ? B.Start : B.Start - 1e6f) < (Blasts[Oldest].Actor ? Blasts[Oldest].Start : Blasts[Oldest].Start - 1e6f) )
				Oldest = j;
			if( B.Radius && Now - B.Start < 0.1f && (B.Location - Actor->Location).SizeSquared() < Square(128.f) )
				Radius = 0.f;
		}
		if( Slot == INDEX_NONE )
		{
			Slot = Oldest;
			Blasts[Slot].Actor		= Actor;
			Blasts[Slot].Location	= Actor->Location;
			Blasts[Slot].Radius		= Radius;
			Blasts[Slot].Start		= Now;
		}
		Seen[Slot] = 1;
	}

	INT Count = 0;
	for( INT j=0; j<ARRAY_COUNT(Blasts); j++ )
	{
		FBlast& B = Blasts[j];
		if( !Seen[j] )
			B.Actor = NULL;
		if( B.Radius && Now - B.Start < Duration && Count < HEAT_BLASTS )
		{
			Out[Count]					= FPlane(ViewWorldToCamera.TransformFVector(B.Location),Max((Now - B.Start) / Duration,0.001f));
			Out[HEAT_BLASTS + Count++]	= FPlane(B.Radius,0,0,0);
		}
	}
}

// The focus follows what the crosshair rests on, eased in diopters like an eye or a lens refocusing.
FLOAT FOpenGLRenderInterface::PickFocus()
{
	const FLOAT			Range = 16384.f;
	FMatrix				CameraToWorld = ViewWorldToCamera.Inverse();
	FVector				Camera = CameraToWorld.TransformFVector(FVector(0,0,0));
	APlayerController*	Player = Viewport->Actor;
	FCheckResult		Hit;
	FLOAT				Distance = Range;
	if( Player && Player->XLevel && !Player->XLevel->SingleLineCheck(Hit,Player->ViewTarget,CameraToWorld.TransformFVector(FVector(0,0,Range)),Camera,TRACE_World | TRACE_Pawns) )
		Distance = Max(Hit.Time * Range,16.f);
	DOUBLE	Now = appSeconds();
	FLOAT	Target = 1.f / Distance;
	FocusDiopters = Now - FocusTime > 1.0 ? Target : FocusDiopters + (Target - FocusDiopters) * (1.f - appExp((FocusTime - Now) / 0.15));
	FocusTime = Now;
	return 1.f / FocusDiopters;
}

// The light contact shadows follow: the sun if the level has one, otherwise the light strongest at
// the camera among those that reach its leaf and those that lit actors this frame.
FPlane FOpenGLRenderInterface::PickShadowLight()
{
	FVector Camera = ViewWorldToCamera.Inverse().TransformFVector(FVector(0,0,0));
	ULevel* Level = Viewport->Actor ? Viewport->Actor->XLevel : NULL;
	if( Level && Level->Model && Level->Model->Leaves.Num() )
	{
		UModel*			Model = Level->Model;
		FPointRegion	Region = Model->PointRegion(Viewport->Actor->Level,Camera);
		if( Region.iLeaf != INDEX_NONE && Model->Leaves(Region.iLeaf).iPermeating != INDEX_NONE )
			for( INT i=Model->Leaves(Region.iLeaf).iPermeating; Model->Lights(i); i++ )
				WorldLights.AddUniqueItem(Model->Lights(i)->GetLightRenderData());
	}

	FDynamicLight	*Best = NULL, *Kept = NULL;
	FLOAT			BestScore = 0.f, KeptScore = 0.f;
	for( INT i=0; i<WorldLights.Num(); i++ )
	{
		FDynamicLight* Light = WorldLights(i);
		if( !Light || !Light->Actor || Light->Actor->LightType == LT_None )
			continue;
		FLOAT Brightness = Light->Color.X * 0.299f + Light->Color.Y * 0.587f + Light->Color.Z * 0.114f,
			Score = Light->Actor->LightEffect == LE_Sunlight ? 1000.f + Brightness
				: Brightness * Square(Max(0.f,1.f - (Light->Position - Camera).SizeSquared() / Square(Light->Radius)));
		if( Light->Actor == RenDev->ShadowLight )
		{
			Kept = Light;
			KeptScore = Score;
		}
		if( Score > BestScore )
		{
			Best = Light;
			BestScore = Score;
		}
	}
	// The shadows only turn to a clearly stronger light, similar ones would make them flicker.
	if( Kept && KeptScore > 0.f && BestScore < KeptScore * 1.25f )
		Best = Kept;
	RenDev->ShadowLight = Best ? Best->Actor : NULL;
	if( !Best )
		return FPlane(0,0,0,0);
	if( Best->Actor->LightEffect == LE_Sunlight )
		return FPlane(ViewWorldToCamera.TransformNormal(-Best->Direction).SafeNormal(),0.f);
	return FPlane(ViewWorldToCamera.TransformFVector(Best->Position),Best->Radius);
}
