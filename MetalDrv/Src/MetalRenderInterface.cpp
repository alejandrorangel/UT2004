// The FRenderInterface of MetalDrv, as OpenGLRenderInterface.cpp, but every draw is described in full
// for MetalBackend instead of changing GL state. Dynamic vertices and indices live in the frame's
// transient memory, so their offsets travel with the stream and the first vertex the engine gets back is 0.

#include "MetalDrv.h"

FMetalRenderInterface::FMetalRenderInterface(UMetalRenderDevice* InRenDev)
:	RenDev(InRenDev)
,	Viewport(NULL)
,	CurrentState(&SavedStates[0])
,	SavedStateIndex(0)
,	PrecacheMode(PRECACHE_All)
,	InWorld(0)
,	ViewModel(0)
,	WorldDrawn(0)
,	FogUp(0,0,1)
,	ViewWorldToCamera(FMatrix::Identity)
,	ViewCameraToScreen(FMatrix::Identity)
,	ViewFog(0,0,0,0)
,	ViewFogColor(0,0,0,0)
,	DynamicStride(0)
,	DynamicSize(0)
,	DynamicComponents(0)
{
	appMemzero(SavedStates,sizeof(SavedStates));
	SavedStates[0].Material.Reset();
}

void FMetalRenderInterface::Locked(UViewport* InViewport)
{
	Viewport = InViewport;
	SavedStateIndex = 0;
	CurrentState = &SavedStates[0];
	CurrentState->RenderTarget		= NULL;
	CurrentState->ViewportX			= 0;
	CurrentState->ViewportY			= 0;
	CurrentState->ViewportWidth		= Viewport->SizeX;
	CurrentState->ViewportHeight	= Viewport->SizeY;
	InWorld = ViewModel = WorldDrawn = ProbeValid = 0;
	PushState();
}

void FMetalRenderInterface::Unlocked()
{
	EndWorld();
	PopState();
	check(SavedStateIndex == 0);
}

void FMetalRenderInterface::PushState()
{
	check(SavedStateIndex + 1 < MTL_MAX_STATE_DEPTH);
	appMemcpy(&SavedStates[SavedStateIndex + 1],&SavedStates[SavedStateIndex],sizeof(FSavedState));
	CurrentState = &SavedStates[++SavedStateIndex];
}

void FMetalRenderInterface::PopState()
{
	if( SavedStateIndex == 0 )
		appErrorf(TEXT("PopState stack underflow"));
	CurrentState = &SavedStates[--SavedStateIndex];
}

FMetalTextureResource* FMetalRenderInterface::CacheTexture(FBaseTexture* Texture)
{
	FMetalTextureResource* Result = (FMetalTextureResource*)RenDev->GetCachedResource(Texture->GetCacheId());
	if( !Result )
		Result = new FMetalTextureResource(RenDev,Texture->GetCacheId());
	if( Result->CachedRevision != Texture->GetRevision() )
		Result->Cache(Texture);
	return Result;
}

UBOOL FMetalRenderInterface::SetRenderTarget(FRenderTarget* RenderTarget)
{
	FMetalTextureResource* Target = CacheTexture(RenderTarget);
	if( !Target->Texture || !Target->Depth )
		return 0;
	CurrentState->RenderTarget		= Target;
	CurrentState->ViewportX			= 0;
	CurrentState->ViewportY			= 0;
	CurrentState->ViewportWidth		= Target->Width;
	CurrentState->ViewportHeight	= Target->Height;
	return 1;
}

void FMetalRenderInterface::SetViewport(INT X,INT Y,INT Width,INT Height)
{
	CurrentState->ViewportX			= X;
	CurrentState->ViewportY			= Y;
	CurrentState->ViewportWidth		= Width;
	CurrentState->ViewportHeight	= Height;
}

// As OpenGLDrv's CommitTarget. A render target takes the viewport as it is. The world, the overlay and the
// drawable map the viewport's pixels onto theirs, which are more on a Retina display and fewer for a scaled world.
UBOOL FMetalRenderInterface::CommitTarget(FSavedState* S,INT* Rect,UBOOL ToOverlay)
{
	FMetalTarget	Target;
	appMemzero(&Target,sizeof(Target));
	FMetalWorld&	World = RenDev->World;
	if( S->RenderTarget )
	{
		Target.NumColors	= 1;
		Target.Color[0]		= S->RenderTarget->Texture;
		Target.Depth		= S->RenderTarget->Depth;
		MetalSetTarget(RenDev->Backend,&Target);
		MetalSetPassName(RenDev->Backend,"Render target");
		Rect[0] = S->ViewportX;
		Rect[1] = S->ViewportY;
		Rect[2] = S->ViewportWidth;
		Rect[3] = S->ViewportHeight;
		return 0;
	}
	INT		MainWidth = RenDev->DrawableWidth, MainHeight = RenDev->DrawableHeight;
	UBOOL	BottomUp = 1;
	if( ToOverlay )
	{
		FMetalPostTarget& Overlay = RenDev->OverlayTarget;
		RenDev->CreatePostTarget(Overlay,MainWidth,MainHeight,MPF_RGBA8);
		Target.NumColors	= 1;
		Target.Color[0]		= Overlay.Texture;
		MetalSetTarget(RenDev->Backend,&Target);
		MetalSetPassName(RenDev->Backend,"Labels in the world");
		if( !OverlayUsed )
		{
			INT Full[4] = { 0, 0, MainWidth, MainHeight };
			MetalClear(RenDev->Backend,1,0,0,0,0,0,1.f,Full);
			OverlayUsed = 1;
		}
	}
	else if( InWorld && World.Color )
	{
		Target.NumColors	= World.Extra[0] ? 1 + MET_Max + (World.Velocity ? 1 : 0) : 1;
		Target.Color[0]		= World.Samples ? World.MultisampleColor : World.Color;
		Target.Resolve[0]	= World.Samples ? World.Color : NULL;
		for( INT i=0; World.Extra[0] && i<MET_Max; i++ )
		{
			Target.Color[1 + i]		= World.Samples ? World.MultisampleExtra[i] : World.Extra[i];
			Target.Resolve[1 + i]	= World.Samples ? World.Extra[i] : NULL;
		}
		if( World.Extra[0] && World.Velocity )
		{
			Target.Color[1 + MET_Max]	= World.Samples ? World.MultisampleVelocity : World.Velocity;
			Target.Resolve[1 + MET_Max]	= World.Samples ? World.Velocity : NULL;
		}
		Target.Depth		= World.Samples ? World.MultisampleDepth : World.Depth;
		Target.DepthResolve	= World.Samples ? World.Depth : NULL;
		MetalSetTarget(RenDev->Backend,&Target);
		MetalSetPassName(RenDev->Backend,ViewModel ? "Weapon" : "World");
		MainWidth	= World.Width;
		MainHeight	= World.Height;
	}
	else
	{
		MetalSetTarget(RenDev->Backend,NULL);
		BottomUp = 0;
		MetalSetPassName(RenDev->Backend,"HUD and menus");
	}
	INT	SW = Max(Viewport->SizeX,1), SH = Max(Viewport->SizeY,1),
		X0 = S->ViewportX * MainWidth / SW,
		Y0 = S->ViewportY * MainHeight / SH,
		X1 = ((S->ViewportX + S->ViewportWidth) * MainWidth + SW - 1) / SW,
		Y1 = ((S->ViewportY + S->ViewportHeight) * MainHeight + SH - 1) / SH;
	Rect[0] = X0;
	// A bottom up target has the view's top rows at its bottom.
	Rect[1] = BottomUp ? MainHeight - Y1 : Y0;
	Rect[2] = X1 - X0;
	Rect[3] = Y1 - Y0;
	return BottomUp;
}

void FMetalRenderInterface::Clear(UBOOL UseColor,FColor Color,UBOOL UseDepth,FLOAT Depth,UBOOL UseStencil,DWORD Stencil)
{
	// The HUD clears depth for the weapon, its depth range already keeps it in front.
	if( ViewModel && !CurrentState->RenderTarget )
	{
		if( !UseColor )
			return;
		EndWorld();
	}
	// Sky zones and mirrors draw first and the level clears depth over them, their beams belong to their depth.
	if( UseDepth && InWorld && !CurrentState->RenderTarget )
		DrawDeferred();
	if( !RenDev->FrameBegun || (!UseColor && !UseDepth) )
		return;
	INT Rect[4];
	CommitTarget(CurrentState,Rect);
	// The world's alpha is the heat haze mask, nothing is hot yet.
	FLOAT Alpha = InWorld && !CurrentState->RenderTarget ? 0.f : Color.A / 255.f;
	MetalClear(RenDev->Backend,UseColor != 0,Color.R / 255.f,Color.G / 255.f,Color.B / 255.f,Alpha,UseDepth != 0,Depth,Rect);
}

void FMetalRenderInterface::BeginWorld()
{
	InWorld = 1;
	ViewModel = WorldDrawn = OverlayUsed = ProbeValid = 0;
	ViewFog = FPlane(0,0,0,0);
	View.WorldLights.Empty();
	// The engine's clears before the world began reached the drawable.
	if( RenDev->FrameBegun )
	{
		FSavedState Full = *CurrentState;
		Full.RenderTarget	= NULL;
		Full.ViewportX		= Full.ViewportY = 0;
		Full.ViewportWidth	= Viewport->SizeX;
		Full.ViewportHeight	= Viewport->SizeY;
		INT Rect[4];
		CommitTarget(&Full,Rect);
		MetalClear(RenDev->Backend,1,0,0,0,0,1,1.f,Rect);
	}
}

void FMetalRenderInterface::BeginViewModel(const FMatrix& WorldToCamera,const FMatrix& CameraToScreen)
{
	if( !InWorld )
		return;
	DrawDeferred();
	ViewModel			= 1;
	ViewWorldToCamera	= WorldToCamera;
	ViewCameraToScreen	= CameraToScreen;
}

// Post processing only applies to the world. The HUD and menus draw over it unchanged and with their own depth.
void FMetalRenderInterface::EndWorld()
{
	if( !InWorld )
		return;
	DrawDeferred();
	// Depth needs the player's projection and the level in the world target, letterboxing moves the projection off it.
	UBOOL ViewValid = ViewModel && WorldDrawn && !Viewport->bRenderCinematics;
	InWorld = ViewModel = 0;
	if( !RenDev->FrameBegun )
	{
		View.WorldLights.Empty();
		return;
	}
	FPlane Light(0,0,0,0);
	if( ViewValid && RenDev->ContactShadows )
		Light = View.PickShadowLight(Viewport,ViewWorldToCamera);
	FLOAT Gamma = ParseParam(appCmdLine(),TEXT("NOGAMMA")) ? 1.f : Viewport->GetOuterUClient()->Gamma;
	FPlane BlastWaves[2 * HEAT_BLASTS];
	appMemzero(BlastWaves,sizeof(BlastWaves));
	if( ViewValid && RenDev->HeatHaze )
		View.PickBlasts(Viewport,ViewWorldToCamera,BlastWaves);
	RenDev->PostProcess(ViewValid,Light,Gamma,ViewValid && RenDev->DepthOfField ? View.PickFocus(Viewport,ViewWorldToCamera) : 0.f,
		ViewValid && RenDev->VolumetricFog ? RenDev->PickFogLights(Viewport,ViewWorldToCamera,ViewCameraToScreen,ViewFog) : NULL,BlastWaves);
	View.WorldLights.Empty();
	OverlayUsed = 0;
	INT Full[4] = { 0, 0, RenDev->DrawableWidth, RenDev->DrawableHeight };
	MetalSetTarget(RenDev->Backend,NULL);
	MetalClear(RenDev->Backend,0,0,0,0,0,1,1.f,Full);
}

void FMetalRenderInterface::DrawDeferred()
{
	if( !DeferredDraws.Num() )
		return;
	PushState();
	for( INT i=0; i<DeferredDraws.Num(); i++ )
	{
		FDeferredDraw& D = DeferredDraws(i);
		*CurrentState = D.State;
		CurrentState->Material.Beam = 0;
		Draw(D.Type,D.FirstIndex,D.NumPrimitives,0);
	}
	PopState();
	DeferredDraws.Empty(DeferredDraws.Num());
}

void FMetalRenderInterface::SetCullMode(ECullMode CullMode)
{
	CurrentState->CullMode = CullMode;
}

void FMetalRenderInterface::SetAmbientLight(FColor Color)
{
	CurrentState->AmbientLightColor = Color;
}

void FMetalRenderInterface::EnableLighting(UBOOL UseDynamic,UBOOL UseStatic,UBOOL Modulate2X,FBaseTexture* Lightmap,UBOOL LightingOnly,FSphere LitSphere)
{
	CurrentState->UseDynamicLighting	= UseDynamic;
	CurrentState->UseStaticLighting		= UseStatic;
	CurrentState->LightingModulate2X	= Modulate2X;
	CurrentState->Lightmap				= Lightmap ? CacheTexture(Lightmap) : NULL;
	CurrentState->LightingOnly			= LightingOnly;
	CurrentState->LitSphere				= LitSphere;
}

void FMetalRenderInterface::SetLight(INT LightIndex,FDynamicLight* Light,FLOAT Scale)
{
	if( LightIndex >= GLSL_MAX_LIGHTS )
		return;
	CurrentState->LightEnabled[LightIndex] = Light != NULL;
	if( !Light )
		return;
	// Terrain passes lights from its stack, only those an actor owns outlive the call.
	if( InWorld && Light->Actor && Light->Actor->LightRenderData == Light )
		View.WorldLights.AddUniqueItem(Light);
	CurrentState->Lights[LightIndex] = GLSLLight(Light,Scale,CurrentState->LitSphere);
}

void FMetalRenderInterface::SetDistanceFog(UBOOL Enable,FLOAT FogStart,FLOAT FogEnd,FColor Color)
{
	CurrentState->FogEnabled	= Enable;
	CurrentState->FogStart		= Min(FogStart,FogEnd - 1.f);
	CurrentState->FogEnd		= FogEnd;
	CurrentState->FogColor		= Color;
	// The level sets the fog of the player's zone first, its sky, mirrors and coronas follow.
	if( InWorld && !ViewModel && !CurrentState->RenderTarget && ViewFog.W == 0.f )
	{
		ViewFog			= FPlane(CurrentState->FogStart,FogEnd,Enable ? 1.f : 0.f,1.f);
		ViewFogColor	= Color.Plane();
	}
}

void FMetalRenderInterface::SetGlobalColor(FColor Color)
{
	FMetalMaterialState& Material = CurrentState->Material;
	if( Material.GlobalColorConstant != INDEX_NONE )
		Material.Constants[Material.GlobalColorConstant] = Color.Plane();
}

void FMetalRenderInterface::SetTransform(ETransformType Type,const FMatrix& Matrix)
{
	if( Type == TT_LocalToWorld )
		CurrentState->LocalToWorld = Matrix;
	else if( Type == TT_WorldToCamera )
		CurrentState->WorldToCamera = Matrix;
	else if( Type == TT_CameraToScreen )
		CurrentState->CameraToScreen = Matrix;
}

void FMetalRenderInterface::SetZBias(INT ZBias)
{
	CurrentState->ZBias = ZBias;
}

static INT CacheStream(UMetalRenderDevice* RenDev,FVertexStream* Source,FMetalStreamState& Out)
{
	INT Size = 0;
	FMetalVertexStream* Stream = (FMetalVertexStream*)RenDev->GetCachedResource(Source->GetCacheId());
	if( !Stream )
		Stream = new FMetalVertexStream(RenDev,Source->GetCacheId());
	// Frames count from one, so a new stream never looks changed the frame before.
	DWORD	Frame	= RenDev->FrameCount + 1;
	UBOOL	Changed	= Stream->CachedRevision != Source->GetRevision();
	if( Changed || (Stream->Transient ? Stream->TransientFrame != Frame : !Stream->Buffer) )
	{
		Size = Source->GetSize();
		// A buffer of its own for every pawn's skin on every frame took 2% of a 16 bot match.
		if( Changed && Stream->ChangedFrame && Stream->ChangedFrame + 1 >= Frame )
		{
			Source->GetStreamData(MetalTransient(RenDev->Backend,Size,16,&Stream->TransientBuffer,&Stream->TransientOffset));
			Stream->CachedRevision	= Source->GetRevision();
			Stream->TransientFrame	= Frame;
			Stream->Transient		= 1;
		}
		else
		{
			Stream->Cache(Source);
			Stream->Transient = 0;
		}
		if( Changed )
			Stream->ChangedFrame = Frame;
	}
	Out.Buffer			= Stream->Transient ? Stream->TransientBuffer : Stream->Buffer;
	Out.Offset			= Stream->Transient ? Stream->TransientOffset : 0;
	Out.Stride			= Source->GetStride();
	Out.NumComponents	= Source->GetComponents(Out.Components);
	return Size;
}

INT FMetalRenderInterface::SetVertexStreams(EVertexShader Shader,FVertexStream** Streams,INT NumStreams)
{
	INT Size = 0;
	NumStreams = Min<INT>(NumStreams,MTL_MAX_STREAMS);
	for( INT i=0; i<NumStreams; i++ )
		Size += CacheStream(RenDev,Streams[i],CurrentState->Streams[i]);
	CurrentState->NumStreams = NumStreams;
	CurrentState->Source = NumStreams ? Streams[0] : NULL;
	return Size;
}

UBOOL FMetalRenderInterface::SetInstanceStream(FVertexStream* Instances,const FMatrix* WorldToLightmap,const FPlane* Range,const FPlane* Wind)
{
	CurrentState->InstanceRange = Range ? *Range : FPlane(0.f,1e30f,1.f,1.f);
	CurrentState->InstanceWind = Wind ? *Wind : FPlane(0.f,0.f,0.f,0.f);
	CurrentState->Instanced = Instances != NULL;
	if( Instances )
		CacheStream(RenDev,Instances,CurrentState->Instances);
	if( WorldToLightmap )
		CurrentState->WorldToLightmap = *WorldToLightmap;
	else
		appMemzero(&CurrentState->WorldToLightmap,sizeof(FMatrix));
	return 1;
}

INT FMetalRenderInterface::UseDynamicVertices(FMetalBuffer* Buffer,INT Offset,INT Stride,const FVertexComponent* Components,INT NumComponents)
{
	FMetalStreamState& Out = CurrentState->Streams[0];
	Out.Buffer			= Buffer;
	Out.Offset			= Offset;
	Out.Stride			= Stride;
	Out.NumComponents	= NumComponents;
	appMemcpy(Out.Components,Components,NumComponents * sizeof(FVertexComponent));
	CurrentState->NumStreams = 1;
	CurrentState->Source = NULL;
	return 0;
}

INT FMetalRenderInterface::SetDynamicStream(EVertexShader Shader,FVertexStream* Stream)
{
	FVertexComponent Components[MAX_VERTEX_COMPONENTS];
	INT NumComponents = Stream->GetComponents(Components), Offset;
	FMetalBuffer* Buffer;
	if( void* Dest = MetalTransient(RenDev->Backend,Max(Stream->GetSize(),4),16,&Buffer,&Offset) )
		if( Stream->GetSize() > 0 )
			Stream->GetStreamData(Dest);
	return UseDynamicVertices(Buffer,Offset,Stream->GetStride(),Components,NumComponents);
}

INT FMetalRenderInterface::SetIndexBuffer(FIndexBuffer* IndexBuffer,INT BaseVertexIndex)
{
	if( !IndexBuffer )
	{
		CurrentState->IndexBuffer		= NULL;
		CurrentState->IndexBufferBase	= 0;
		return 0;
	}
	INT Size = 0;
	FMetalIndexBuffer* Buffer = (FMetalIndexBuffer*)RenDev->GetCachedResource(IndexBuffer->GetCacheId());
	if( !Buffer )
		Buffer = new FMetalIndexBuffer(RenDev,IndexBuffer->GetCacheId());
	if( Buffer->CachedRevision != IndexBuffer->GetRevision() || !Buffer->Buffer )
	{
		Size = IndexBuffer->GetSize();
		Buffer->Cache(IndexBuffer);
	}
	CurrentState->IndexBuffer		= Buffer->Buffer;
	CurrentState->IndexOffset		= 0;
	CurrentState->IndexSize			= IndexBuffer->GetIndexSize();
	CurrentState->IndexBufferBase	= BaseVertexIndex;
	return Size;
}

INT FMetalRenderInterface::SetDynamicIndexBuffer(FIndexBuffer* IndexBuffer,INT BaseVertexIndex)
{
	INT Offset;
	FMetalBuffer* Buffer;
	if( void* Dest = MetalTransient(RenDev->Backend,Max(IndexBuffer->GetSize(),4),4,&Buffer,&Offset) )
		if( IndexBuffer->GetSize() > 0 )
			IndexBuffer->GetContents(Dest);
	CurrentState->IndexBuffer		= Buffer;
	CurrentState->IndexOffset		= Offset;
	CurrentState->IndexSize			= IndexBuffer->GetIndexSize();
	CurrentState->IndexBufferBase	= BaseVertexIndex;
	return 0;
}

int FMetalRenderInterface::LockDynBuffer(BYTE** OutBuffer,int NumVerts,int Stride,DWORD ComponentFlags)
{
	if( NumVerts <= 0 )
	{
		*OutBuffer = NULL;
		return 0;
	}
	NumVerts = Min(NumVerts,MTL_MAX_QUADS * 4 - 1);
	if( DynamicVertices.Num() < NumVerts * Stride )
		DynamicVertices.Add(NumVerts * Stride - DynamicVertices.Num());
	DynamicStride		= Stride;
	DynamicSize			= NumVerts * Stride;
	DynamicComponents	= ComponentFlags;
	*OutBuffer = &DynamicVertices(0);
	return NumVerts;
}

int FMetalRenderInterface::UnlockDynBuffer()
{
	FVertexComponent	Components[MAX_VERTEX_COMPONENTS];
	INT					NumComponents = 0;
	if( DynamicComponents & VF_Position )	Components[NumComponents++] = FVertexComponent(CT_Float3,FVF_Position);
	if( DynamicComponents & VF_Normal )		Components[NumComponents++] = FVertexComponent(CT_Float3,FVF_Normal);
	if( DynamicComponents & VF_Diffuse )	Components[NumComponents++] = FVertexComponent(CT_Color,FVF_Diffuse);
	if( DynamicComponents & VF_Specular )	Components[NumComponents++] = FVertexComponent(CT_Color,FVF_Specular);
	if( DynamicComponents & VF_Tex1 )		Components[NumComponents++] = FVertexComponent(CT_Float2,FVF_TexCoord0);
	if( DynamicComponents & VF_Tex2 )		Components[NumComponents++] = FVertexComponent(CT_Float2,FVF_TexCoord1);
	INT Offset;
	FMetalBuffer* Buffer;
	if( void* Dest = MetalTransient(RenDev->Backend,Max(DynamicSize,4),16,&Buffer,&Offset) )
		if( DynamicSize > 0 )
			appMemcpy(Dest,&DynamicVertices(0),DynamicSize);
	return UseDynamicVertices(Buffer,Offset,DynamicStride,Components,NumComponents);
}

void FMetalRenderInterface::DrawDynQuads(INT NumPrimitives)
{
	DrawQuads(UnlockDynBuffer(),NumPrimitives);
}

void FMetalRenderInterface::DrawQuads(INT FirstVertex,INT NumPrimitives)
{
	if( !NumPrimitives )
		return;
	if( !RenDev->QuadIndices )
	{
		RenDev->QuadIndices = MetalCreateBuffer(RenDev->Backend,MTL_MAX_QUADS * 6 * sizeof(_WORD));
		_WORD* Indices = (_WORD*)MetalBufferContents(RenDev->QuadIndices);
		for( INT i=0; i<MTL_MAX_QUADS; i++ )
		{
			_WORD* Quad = &Indices[i * 6];
			Quad[0] = i * 4; Quad[1] = i * 4 + 1; Quad[2] = i * 4 + 2;
			Quad[3] = i * 4; Quad[4] = i * 4 + 2; Quad[5] = i * 4 + 3;
		}
	}
	CurrentState->IndexBuffer		= RenDev->QuadIndices;
	CurrentState->IndexOffset		= 0;
	CurrentState->IndexSize			= sizeof(_WORD);
	CurrentState->IndexBufferBase	= FirstVertex;
	DrawPrimitive(PT_TriangleList,0,Min<INT>(NumPrimitives,MTL_MAX_QUADS) * 2,0,NumPrimitives * 4 - 1);
}

void FMetalRenderInterface::DrawInstanced(EPrimitiveType PrimitiveType,INT FirstIndex,INT NumPrimitives,INT NumInstances)
{
	if( CurrentState->Instanced && CurrentState->IndexBuffer && NumInstances > 0 )
		Draw(PrimitiveType,FirstIndex,NumPrimitives,NumInstances);
}

void FMetalRenderInterface::DrawPrimitive(EPrimitiveType PrimitiveType,INT FirstIndex,INT NumPrimitives,INT MinIndex,INT MaxIndex)
{
	// A program built for instances reads attributes a plain draw does not feed.
	if( !CurrentState->Instanced )
		Draw(PrimitiveType,FirstIndex,NumPrimitives,0);
}

static void PutUniform(TArray<BYTE>& Uniforms,INT Offset,const void* Data,INT Size)
{
	if( Offset != INDEX_NONE && Offset + Size <= Uniforms.Num() )
		appMemcpy(&Uniforms(Offset),Data,Size);
}

// NumInstances is 0 for a plain draw.
void FMetalRenderInterface::Draw(EPrimitiveType PrimitiveType,INT FirstIndex,INT NumPrimitives,INT NumInstances)
{
	guard(FMetalRenderInterface::Draw);

	FSavedState*			S = CurrentState;
	FMetalMaterialState&	M = S->Material;
	FMetalProgramEntry*		P = M.Program;
	// Render targets may be drawn only once, so they wait instead of keeping the hole.
	if( NumPrimitives <= 0 || !RenDev->FrameBegun || !P || !RenDev->ProgramReady(P,S->RenderTarget != NULL) )
		return;

	// The engine sorts translucent actors by their centre, which puts long beams behind foliage they stand in
	// front of. Adding is order independent, so beams wait until the level is done.
	if( M.Beam && !NumInstances && InWorld && !ViewModel && !S->RenderTarget && S->Source )
	{
		FDeferredDraw& Deferred	= DeferredDraws(DeferredDraws.Add());
		Deferred.State			= *S;
		// Flat faces would each get one brightness, the soft edge needs normals that turn across them.
		Deferred.State.Streams[0].Buffer = RenDev->SmoothStream(S->Source);
		Deferred.State.Source	= NULL;
		Deferred.Type			= PrimitiveType;
		Deferred.FirstIndex		= FirstIndex;
		Deferred.NumPrimitives	= NumPrimitives;
		return;
	}

	// The first 2D draw after the weapon ends the world.
	UBOOL Perspective = S->CameraToScreen.M[2][3] == 1.f;
	if( InWorld && !S->RenderTarget )
	{
		if( !ViewModel )
			WorldDrawn |= Perspective;
		else if( !Perspective )
			EndWorld();
	}
	// Labels the level draws over itself stay out of its post processing, like the HUD. The overlay keeps
	// premultiplied alpha, which holds blending over and adding but not multiplying.
	UBOOL ToOverlay = InWorld && !ViewModel && WorldDrawn && !Perspective && !S->RenderTarget
		&& (M.DstBlend == GB_OneMinusSrcAlpha || M.DstBlend == GB_One);

	static FMetalDraw D;
	appMemzero(&D,sizeof(D));
	D.Program = P->Program;

	// Indices, which a fan has to be turned into.
	UBOOL Indexed = S->IndexBuffer != NULL;
	switch( PrimitiveType )
	{
	case PT_TriangleStrip:	D.Primitive = MP_TriangleStrip;	D.Count = NumPrimitives + 2; break;
	case PT_PointList:		D.Primitive = MP_Points;		D.Count = NumPrimitives; break;
	case PT_LineList:		D.Primitive = MP_Lines;			D.Count = NumPrimitives * 2; break;
	default:				D.Primitive = MP_Triangles;		D.Count = NumPrimitives * 3; break;
	}
	if( PrimitiveType == PT_TriangleFan )
	{
		INT Offset;
		DWORD* Out = (DWORD*)MetalTransient(RenDev->Backend,D.Count * sizeof(DWORD),4,&D.Indices,&Offset);
		const BYTE* In = Indexed ? (const BYTE*)MetalBufferContents(S->IndexBuffer) + S->IndexOffset + FirstIndex * S->IndexSize : NULL;
		for( INT i=0; i<NumPrimitives; i++ )
			for( INT Corner=0; Corner<3; Corner++ )
			{
				INT At = Corner == 0 ? 0 : i + Corner;
				*Out++ = !In ? FirstIndex + At : S->IndexSize == 4 ? ((const DWORD*)In)[At] : ((const _WORD*)In)[At];
			}
		D.IndexOffset	= Offset;
		D.IndexSize		= 4;
		D.BaseVertex	= Indexed ? S->IndexBufferBase : 0;
	}
	else if( Indexed )
	{
		D.Indices		= S->IndexBuffer;
		D.IndexOffset	= S->IndexOffset + FirstIndex * S->IndexSize;
		D.IndexSize		= S->IndexSize;
		D.BaseVertex	= S->IndexBufferBase;
	}
	else
		D.First = FirstIndex;
	D.Instances = NumInstances;

	// Streams, attribute by attribute as OpenGLDrv's CommitStreams.
	for( INT i=0; i<MA_Max; i++ )
		D.Defaults[i][3] = 1.f;
	// Without a colour stream D3D lights with its black material emissive, and unlit draws get white.
	FLOAT White = S->UseDynamicLighting ? 0.f : 1.f;
	D.Defaults[MA_Diffuse][0] = D.Defaults[MA_Diffuse][1] = D.Defaults[MA_Diffuse][2] = White;
	for( INT StreamIndex=0; StreamIndex<S->NumStreams + (S->Instanced ? 1 : 0) && D.NumStreams<METAL_MAX_STREAMS; StreamIndex++ )
	{
		UBOOL				PerInstance = StreamIndex == S->NumStreams;
		FMetalStreamState&	Stream = PerInstance ? S->Instances : S->Streams[StreamIndex];
		if( !Stream.Buffer )
			continue;
		INT				Index = D.NumStreams++;
		FMetalStream&	Out = D.Streams[Index];
		Out.Buffer		= Stream.Buffer;
		Out.Offset		= Stream.Offset;
		Out.Stride		= Stream.Stride;
		Out.PerInstance	= PerInstance != 0;
		INT Offset = 0;
		for( INT i=0; i<Stream.NumComponents; i++ )
		{
			FVertexComponent&	Component = Stream.Components[i];
			INT					Size = Component.Type == CT_Color ? 4 : 4 - Component.Type;
			INT					Location = Component.Function == FVF_Position ? MA_Position
									: Component.Function == FVF_Normal ? MA_Normal
									: Component.Function == FVF_Diffuse ? MA_Diffuse
									: Component.Function == FVF_Specular ? MA_Specular
									: Component.Function >= FVF_Instance0 ? MA_Instance0 + (Component.Function - FVF_Instance0)
									: MA_TexCoord0 + (Component.Function - FVF_TexCoord0);
			if( Location >= 0 && Location < MA_Max )
			{
				D.Attributes[Location].Format	= Component.Type == CT_Color ? MVF_Color : MVF_Float1 + Size - 1;
				D.Attributes[Location].Stream	= Index;
				D.Attributes[Location].Offset	= Offset;
			}
			Offset += Component.Type == CT_Color ? 4 : Size * sizeof(FLOAT);
		}
	}

	// The program's loose uniforms, at the offsets its translation gave them.
	static TArray<BYTE> Uniforms;
	if( Uniforms.Num() < P->UniformSize )
		Uniforms.Add(P->UniformSize - Uniforms.Num());
	if( P->UniformSize )
		appMemzero(&Uniforms(0),P->UniformSize);
	PutUniform(Uniforms,P->Uniforms[MU_LocalToWorld],&S->LocalToWorld.M[0][0],sizeof(FMatrix));
	// Where the object stood the frame before, for the motion the temporal scaler follows. A mesh several objects
	// share, like pickups of one kind, is told apart by the nearest of last frame's transforms. What has none
	// near enough, as something just spawned, counts as standing still.
	FMatrix PrevLocalToWorld = S->LocalToWorld;
	if( RenDev->TemporalActive && InWorld && !ViewModel && !S->RenderTarget && S->Source && S->LocalToWorld != FMatrix::Identity )
	{
		QWORD	Key = S->Source->GetCacheId() ^ ((QWORD)FirstIndex << 40) ^ ((QWORD)NumPrimitives << 16);
		FVector	Origin(S->LocalToWorld.M[3][0],S->LocalToWorld.M[3][1],S->LocalToWorld.M[3][2]);
		if( TArray<FMatrix>* Before = PrevTransforms.Find(Key) )
		{
			FLOAT Best = 512.f * 512.f;
			for( INT i=0; i<Before->Num(); i++ )
			{
				const FMatrix& M = (*Before)(i);
				FLOAT Distance = (FVector(M.M[3][0],M.M[3][1],M.M[3][2]) - Origin).SizeSquared();
				if( Distance < Best )
				{
					Best = Distance;
					PrevLocalToWorld = M;
				}
			}
		}
		TArray<FMatrix>* Now = Transforms.Find(Key);
		if( !Now )
			Now = &Transforms.Set(Key,TArray<FMatrix>());
		// Lighting passes draw an object again with the same transform.
		if( Now->Num() < 64 && (!Now->Num() || appMemcmp(&Now->Last(),&S->LocalToWorld,sizeof(FMatrix)) != 0) )
			Now->AddItem(S->LocalToWorld);
	}
	PutUniform(Uniforms,P->Uniforms[MU_PrevLocalToWorld],&PrevLocalToWorld.M[0][0],sizeof(FMatrix));
	if( P->Uniforms[MU_NormalToWorld] != INDEX_NONE )
	{
		// Normals take the inverse transpose, so scaled meshes light correctly. A std140 mat3 has padded columns.
		FMatrix	Inverse = S->LocalToWorld.Inverse();
		FLOAT	NormalToWorld[3][4];
		appMemzero(NormalToWorld,sizeof(NormalToWorld));
		for( INT Column=0; Column<3; Column++ )
			for( INT Row=0; Row<3; Row++ )
				NormalToWorld[Column][Row] = Inverse.M[Row][Column];
		PutUniform(Uniforms,P->Uniforms[MU_NormalToWorld],NormalToWorld,sizeof(NormalToWorld));
	}
	if( S->Instanced )
	{
		// Wrapped at the period of the shader's waves, which keeps the time precise.
		FPlane Wind(S->InstanceWind.X,S->InstanceWind.Y,appFmod(S->InstanceWind.Z,1024.f),S->InstanceWind.W);
		PutUniform(Uniforms,P->Uniforms[MU_WorldToLightmap],&S->WorldToLightmap.M[0][0],sizeof(FMatrix));
		PutUniform(Uniforms,P->Uniforms[MU_InstanceRange],&S->InstanceRange.X,sizeof(FPlane));
		PutUniform(Uniforms,P->Uniforms[MU_Wind],&Wind.X,sizeof(FPlane));
	}
	PutUniform(Uniforms,P->Uniforms[MU_AlphaRef],&M.AlphaRef,sizeof(FLOAT));
	if( P->Uniforms[MU_Probe] != INDEX_NONE )
	{
		// A vec3 array in std140 has a stride of four floats.
		if( !ProbeValid || ViewModel || appMemcmp(&ProbeLocalToWorld,&S->LocalToWorld,sizeof(FMatrix)) != 0 )
		{
			LastProbe			= View.FindProbe(Viewport,S->LocalToWorld,ViewModel);
			ProbeLocalToWorld	= S->LocalToWorld;
			ProbeValid			= !ViewModel;
		}
		const FGLSLView::FProbe& Found = LastProbe;
		FLOAT Probe[3][4] = { { Found.Origin.X, Found.Origin.Y, Found.Origin.Z, 0 }, { Found.Min.X, Found.Min.Y, Found.Min.Z, 0 }, { Found.Max.X, Found.Max.Y, Found.Max.Z, 0 } };
		PutUniform(Uniforms,P->Uniforms[MU_Probe],Probe,sizeof(Probe));
	}
	for( INT i=0; i<M.NumMatrices; i++ )
		PutUniform(Uniforms,P->Uniforms[MU_Matrix0 + i],&M.Matrices[i].M[0][0],sizeof(FMatrix));
	for( INT i=0; i<M.NumConstants; i++ )
		PutUniform(Uniforms,P->Uniforms[MU_Constant0 + i],&M.Constants[i].X,sizeof(FPlane));
	D.Uniforms		= P->UniformSize ? &Uniforms(0) : NULL;
	D.UniformSize	= P->UniformSize;

	// Where the draw goes. Metal keeps render targets top down like D3D, the world is flipped to GL's bottom up.
	UBOOL BottomUp = CommitTarget(S,D.Viewport,ToOverlay);
	// The sample masks of the alpha coverage and the foliage fade need the target's count, only the world is multisampled.
	FLOAT SampleCount = !S->RenderTarget && !ToOverlay && InWorld && RenDev->World.Color && RenDev->World.Samples ? RenDev->World.Samples : 1.f;
	PutUniform(Uniforms,P->Uniforms[MU_SampleCount],&SampleCount,sizeof(FLOAT));
	D.DepthNear	= 0.f;
	D.DepthFar	= 1.f;
	// The weapon gets the front of the depth range, so walls never cut into it.
	if( InWorld && !S->RenderTarget && !ToOverlay )
	{
		D.DepthNear	= ViewModel ? 0.f : VIEW_MODEL_DEPTH;
		D.DepthFar	= ViewModel ? VIEW_MODEL_DEPTH : 1.f;
	}

	static FGLSLSceneBlock Scene;
	appMemzero(&Scene,sizeof(Scene));
	Scene.WorldToCamera		= S->WorldToCamera;
	// The player's view the frame before. Other views, as the weapon's and the sky zone's, show no motion of their own.
	Scene.PrevWorldToScreen	= RenDev->TemporalActive && RenDev->PrevViewValid && InWorld && !ViewModel && !S->RenderTarget ? RenDev->PrevWorldToScreen : S->WorldToCamera * S->CameraToScreen;
	Scene.CameraToScreen	= S->CameraToScreen;
	// D3D pixel centres sit on integer coordinates. The world is drawn upside down, see MetalDrv.h.
	FLOAT Flip = BottomUp ? -1.f : 1.f;
	Scene.ClipAdjust		= FPlane(Flip,0.f,1.f / Max(D.Viewport[2],1),-Flip / Max(D.Viewport[3],1));
	// The temporal scaler gathers a pixel's area over frames from shifted views of the world. The world is stored
	// bottom up, a step down in clip space is one up its rows.
	if( RenDev->TemporalActive && InWorld && !S->RenderTarget && !ToOverlay )
	{
		Scene.ClipAdjust.Z += 2.f * RenDev->JitterX / Max(D.Viewport[2],1);
		Scene.ClipAdjust.W -= 2.f * RenDev->JitterY / Max(D.Viewport[3],1);
	}
	Scene.Fog				= FPlane(S->FogStart,S->FogEnd,S->FogEnabled ? 1.f : 0.f,0.f);
	Scene.FogColor			= S->FogColor.Plane();
	Scene.Options			= FPlane(S->UseDynamicLighting ? 1.f : 0.f,S->UseStaticLighting ? 1.f : 0.f,S->LightingModulate2X ? 1.f : 0.f,RenDev->FrameCount & 1023);
	// Particles pass camera space vertices with no view transform, they keep the up of the view before them.
	if( S->WorldToCamera != FMatrix::Identity )
		FogUp = S->WorldToCamera.TransformNormal(FVector(0,0,1)).SafeNormal();
	// W tells solid draws they are in the world, where they put out the heat of what they cover.
	UBOOL WorldTarget = InWorld && !S->RenderTarget && !ToOverlay;
	Scene.FogUp				= FPlane(FogUp,WorldTarget ? 1.f : 0.f);
	INT NumLights = 0;
	for( INT i=0; i<GLSL_MAX_LIGHTS; i++ )
	{
		if( !S->LightEnabled[i] )
			continue;
		Scene.LightPosition[NumLights]	= S->Lights[i].Position;
		Scene.LightDirection[NumLights]	= S->Lights[i].Direction;
		Scene.LightColor[NumLights]		= S->Lights[i].Color;
		Scene.LightParams[NumLights]	= S->Lights[i].Params;
		NumLights++;
	}
	FPlane Ambient = S->AmbientLightColor.Plane();
	Scene.Ambient	= FPlane(Ambient.X,Ambient.Y,Ambient.Z,NumLights);
	D.Scene			= &Scene;
	D.SceneSize		= sizeof(Scene);

	D.NumTextures = Min<INT>(M.NumTextures,METAL_MAX_TEXTURES);
	for( INT i=0; i<D.NumTextures; i++ )
	{
		// Only CacheTexture fills the slots, with this device's textures.
		FMetalTextureResource* Texture = static_cast<FMetalTextureResource*>(M.Textures[i]);
		D.Textures[i]		= Texture ? Texture->Texture : NULL;
		D.SamplerFlags[i]	= M.SamplerFlags[i] | (Texture && Texture->NumMips > 1 ? GSF_Mipmapped : 0);
	}

	D.Blend			= !(M.SrcBlend == GB_One && M.DstBlend == GB_Zero);
	D.SrcBlend		= M.SrcBlend;
	D.DstBlend		= M.DstBlend;
	if( D.Blend && ToOverlay )
	{
		// Adding leaves what is beneath visible.
		UBOOL Covers		= M.DstBlend != GB_One;
		D.SeparateAlpha		= 1;
		D.SrcAlphaBlend		= Covers ? GB_One : GB_Zero;
		D.DstAlphaBlend		= Covers ? GB_OneMinusSrcAlpha : GB_One;
	}
	D.DepthTest		= M.ZTest != 0;
	D.DepthWrite	= M.ZWrite != 0;
	// D3D culls by on screen winding, the flip reverses it.
	D.Cull			= (M.TwoSided || S->CullMode == CM_None) ? MC_None : (S->CullMode == CM_CW) != (BottomUp != 0) ? MC_Back : MC_Front;
	if( S->ZBias )
	{
		// D3D9Drv's depth bias, the units are one 24 bit depth step.
		FLOAT Bias = -5.f * S->ZBias / FAR_CLIPPING_PLANE;
		D.DepthSlope	= Bias;
		D.DepthBias		= Bias * 16777216.f;
	}

	// The world's alpha is the heat haze mask. Hot draws add to it and solid ones clear it, as the level's draw
	// order may put the lava under a floor before the floor. Blended ones in front, like smoke, leave it. The mask
	// covers every target, and of the blended draws only those that scale what is beneath them change the
	// reflection's alpha, so they keep writing.
	UBOOL	Scales = M.DstBlend == GB_SrcColor || (M.SrcBlend == GB_Zero && M.DstBlend == GB_OneMinusSrcColor),
			AlphaMask = !WorldTarget || !RenDev->HeatHaze || M.Heat || !D.Blend || Scales;
	if( !AlphaMask )
		for( INT i=0; i<METAL_MAX_COLOR_TARGETS; i++ )
			D.MaskOff[i] = MCH_Alpha;
	// The motion belongs to the surface that holds the depth, what is blended over it leaves it.
	if( D.Blend || !D.DepthWrite || !WorldTarget )
		D.MaskOff[1 + MET_Max] = MCH_All;
	MetalDraw(RenDev->Backend,&D);

	// The mask that keeps blended draws off the heat haze covers every target, so a puddle's reflectivity is
	// drawn once more into the reflection's alpha alone.
	if( M.Reflectivity && !AlphaMask && RenDev->ScreenSpaceReflections && RenDev->World.Extra[0] )
	{
		D.MaskOff[0] = D.MaskOff[2] = MCH_All;
		D.MaskOff[1] = MCH_Red | MCH_Green | MCH_Blue;
		MetalDraw(RenDev->Backend,&D);
	}

	// Leaves and other cutouts blended without depth are drawn again into depth where mostly opaque, so the
	// post processing sees them. Only the perspective world's depth feeds it.
	if( M.DepthPass && InWorld && !S->RenderTarget && Perspective )
	{
		FLOAT AlphaRef = Max(M.AlphaRef,0.5f);
		PutUniform(Uniforms,P->Uniforms[MU_AlphaRef],&AlphaRef,sizeof(FLOAT));
		for( INT i=0; i<METAL_MAX_COLOR_TARGETS; i++ )
			D.MaskOff[i] = MCH_All;
		D.Blend			= 0;
		D.DepthWrite	= 1;
		MetalDraw(RenDev->Backend,&D);
	}

	unguard;
}
