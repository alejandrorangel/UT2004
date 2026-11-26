// What the post processing and the env maps find out about the player's view, see FGLSLView. Moved from
// OpenGLDrv unchanged, it touches no GL.

#include "GLSLMaterial.h"

FGLSLView::FGLSLView()
:	ShadowLight(NULL), FocusDiopters(0.f), FocusTime(0.0), ProbeMap(NAME_None)
{
	appMemzero(Blasts,sizeof(Blasts));
}

// The content keeps no capture point for its cubemaps, so the box is fitted by traces into the level
// from the drawn object's origin. The median of five rays per side keeps one ray through a gap from
// opening the side. Like the fog shadows they pass the skybox, so the sky counts as infinitely far
// and the sky zone stays a scene of its own.
FGLSLView::FProbe FGLSLView::FindProbe(UViewport* Viewport,const FMatrix& LocalToWorld,UBOOL ViewModel)
{
	const FLOAT	Far = 1e8f;
	FProbe		Probe = { FVector(0,0,0), FVector(-Far,-Far,-Far), FVector(Far,Far,Far) };
	ULevel*		Level = Viewport->Actor ? Viewport->Actor->XLevel : NULL;
	// BSP, terrain and world space particles have no object to centre on.
	if( !Level || ViewModel || LocalToWorld == FMatrix::Identity )
		return Probe;
	// By map name, a new level can reuse the old one's address.
	if( Level->GetOuter()->GetFName() != ProbeMap || Probes.Num() >= 16384 )
	{
		Probes.Empty();
		CoarseProbes.Empty();
		ProbeMap = Level->GetOuter()->GetFName();
	}
	FVector	C = LocalToWorld.TransformFVector(FVector(0,0,0));
	QWORD	Key = 0, CoarseKey = 0;
	for( INT Axis=0; Axis<3; Axis++ )
	{
		Key = (Key << 21) | (appRound(C.Component(Axis) / 16.f) & 0x1fffff);
		CoarseKey = (CoarseKey << 21) | (appRound(C.Component(Axis) / 128.f) & 0x1fffff);
	}
	if( FProbe* Found = Probes.Find(Key) )
		return *Found;
	// Thirty traces for every cell a pawn runs into took a sixth of a 16 bot match's frame. What moves
	// borrows the box of the larger cell around it, when nothing stands between it and that box's
	// capture point, as a wall would put it in another room.
	if( FProbe* Coarse = CoarseProbes.Find(CoarseKey) )
	{
		FCheckResult Hit(1.f);
		if( Level->SingleLineCheck(Hit,NULL,Coarse->Origin,C,TRACE_ShadowCast | TRACE_Level | TRACE_LevelGeometry) )
		{
			FProbe Shared = *Coarse;
			Probes.Set(Key,Shared);
			return Shared;
		}
	}

	Probe.Origin = C;
	for( INT Axis=0; Axis<3; Axis++ )
		for( INT Sign=-1; Sign<=1; Sign+=2 )
		{
			FVector	A(0,0,0), U(0,0,0), V(0,0,0);
			A.Component(Axis) = Sign;
			U.Component(Axis == 0 ? 1 : 0) = 0.5f;
			V.Component(Axis == 2 ? 1 : 2) = 0.5f;
			// Water and floors reflect what stands above them, so the sides are traced level and upward.
			// Downward rays find the bed or the bank right at the waterline.
			FVector	Dirs[5] = { A, A + U, A - U, A + V, Axis == 2 ? A - V : A + V * 2.f };
			FLOAT	Distances[5];
			for( INT i=0; i<5; i++ )
			{
				FVector			Dir = Dirs[i].SafeNormal();
				FCheckResult	Hit(1.f);
				Level->SingleLineCheck(Hit,NULL,C + Dir * WORLD_MAX,C,TRACE_ShadowCast | TRACE_Level | TRACE_LevelGeometry);
				FLOAT D = Hit.Time * WORLD_MAX * Abs(Dir.Component(Axis));
				INT j = i;
				for( ; j>0 && Distances[j - 1] > D; j-- )
					Distances[j] = Distances[j - 1];
				Distances[j] = D;
			}
			(Sign < 0 ? Probe.Min : Probe.Max).Component(Axis) = C.Component(Axis) + Sign * Max(Distances[2],64.f);
		}
	// Cubemaps were captured from the middle of the space around them rather than from an object's
	// pivot, which for a fluid surface is the centre of a grid that mostly runs under the terrain.
	for( INT Axis=0; Axis<3; Axis++ )
		if( Probe.Max.Component(Axis) - Probe.Min.Component(Axis) < WORLD_MAX * 0.5f )
			Probe.Origin.Component(Axis) = (Probe.Min.Component(Axis) + Probe.Max.Component(Axis)) * 0.5f;
	Probes.Set(Key,Probe);
	if( !CoarseProbes.Find(CoarseKey) )
		CoarseProbes.Set(CoarseKey,Probe);
	return Probe;
}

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

void FGLSLView::PickBlasts(UViewport* Viewport,const FMatrix& ViewWorldToCamera,FPlane* Out)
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
		FLOAT*	Known = BlastRadii.Find(ClassName);
		FLOAT	Radius = Known ? *Known : BlastRadii.Set(ClassName,BlastRadius(Actor->GetClass()));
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

FLOAT FGLSLView::PickFocus(UViewport* Viewport,const FMatrix& ViewWorldToCamera)
{
	const FLOAT			Range = 16384.f;
	FMatrix				CameraToWorld = FMatrix(ViewWorldToCamera).Inverse();
	FVector				Camera = CameraToWorld.TransformFVector(FVector(0,0,0));
	APlayerController*	Player = Viewport->Actor;
	FCheckResult		Hit;
	FLOAT				Distance = Range;
	// Behind the view target, as when spectating, it is what the view is about. The trace passed it to the
	// wall beyond, or hit the wall the camera was pushed against, and blurred the player either way.
	if( Player && Player->bBehindView && Player->ViewTarget && Player->ViewTarget != Player )
		Distance = Max((Player->ViewTarget->Location - Camera).Size(),16.f);
	// In first person the trace passes the view target, the camera sits inside it.
	else if( Player && Player->XLevel && !Player->XLevel->SingleLineCheck(Hit,Player->ViewTarget,CameraToWorld.TransformFVector(FVector(0,0,Range)),Camera,TRACE_World | TRACE_Pawns) )
		Distance = Max(Hit.Time * Range,16.f);
	DOUBLE	Now = appSeconds();
	FLOAT	Target = 1.f / Distance;
	FocusDiopters = Now - FocusTime > 1.0 ? Target : FocusDiopters + (Target - FocusDiopters) * (1.f - appExp((FocusTime - Now) / 0.15));
	FocusTime = Now;
	return 1.f / FocusDiopters;
}

FPlane FGLSLView::PickShadowLight(UViewport* Viewport,const FMatrix& ViewWorldToCamera)
{
	FVector Camera = FMatrix(ViewWorldToCamera).Inverse().TransformFVector(FVector(0,0,0));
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
		if( Light->Actor == ShadowLight )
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
	ShadowLight = Best ? Best->Actor : NULL;
	if( !Best )
		return FPlane(0,0,0,0);
	if( Best->Actor->LightEffect == LE_Sunlight )
		return FPlane(ViewWorldToCamera.TransformNormal(-Best->Direction).SafeNormal(),0.f);
	return FPlane(ViewWorldToCamera.TransformFVector(Best->Position),Best->Radius);
}
