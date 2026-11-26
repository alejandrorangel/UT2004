// The FRenderInterface of MetalDrv. Only the state stack, viewports and clears work so far, the
// draws are dropped until the buffers, textures and programs exist. See MetalDrv.h.

#include "MetalDrv.h"

FMetalRenderInterface::FMetalRenderInterface(UMetalRenderDevice* InRenDev)
:	RenDev(InRenDev)
,	Viewport(NULL)
,	CurrentState(&SavedStates[0])
,	SavedStateIndex(0)
,	PrecacheMode(PRECACHE_All)
{
	appMemzero(SavedStates,sizeof(SavedStates));
}

void FMetalRenderInterface::Locked(UViewport* InViewport)
{
	Viewport = InViewport;
	SavedStateIndex = 0;
	CurrentState = &SavedStates[0];
	CurrentState->ViewportX			= 0;
	CurrentState->ViewportY			= 0;
	CurrentState->ViewportWidth		= Viewport->SizeX;
	CurrentState->ViewportHeight	= Viewport->SizeY;
	PushState();
}

void FMetalRenderInterface::Unlocked()
{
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
	// TODO: the state applies at the next draw once there are draws, like OpenGLDrv's Commit.
	if( RenDev->FrameBegun )
		MetalSetViewport(RenDev->Backend,CurrentState->ViewportX,CurrentState->ViewportY,CurrentState->ViewportWidth,CurrentState->ViewportHeight);
}

UBOOL FMetalRenderInterface::SetRenderTarget(FRenderTarget* RenderTarget)
{
	// TODO: render to texture, for scripted textures and the cubemap captures. Callers skip what they
	// would draw into it when this fails.
	return 0;
}

void FMetalRenderInterface::SetViewport(INT X,INT Y,INT Width,INT Height)
{
	CurrentState->ViewportX			= X;
	CurrentState->ViewportY			= Y;
	CurrentState->ViewportWidth		= Width;
	CurrentState->ViewportHeight	= Height;
	if( RenDev->FrameBegun )
		MetalSetViewport(RenDev->Backend,X,Y,Width,Height);
}

void FMetalRenderInterface::Clear(UBOOL UseColor,FColor Color,UBOOL UseDepth,FLOAT Depth,UBOOL UseStencil,DWORD Stencil)
{
	if( !RenDev->FrameBegun )
		return;
	MetalClear(RenDev->Backend,UseColor != 0,Color.R / 255.f,Color.G / 255.f,Color.B / 255.f,Color.A / 255.f,UseDepth != 0,Depth);
}

void FMetalRenderInterface::SetCullMode(ECullMode CullMode)
{
	CurrentState->CullMode = CullMode;
}

void FMetalRenderInterface::SetTransform(ETransformType Type,const FMatrix& Matrix)
{
	switch( Type )
	{
	case TT_LocalToWorld:	CurrentState->LocalToWorld		= Matrix; break;
	case TT_WorldToCamera:	CurrentState->WorldToCamera		= Matrix; break;
	case TT_CameraToScreen:	CurrentState->CameraToScreen	= Matrix; break;
	default: break;
	}
}

void FMetalRenderInterface::SetMaterial(UMaterial* Material,FString* ErrorString,UMaterial** ErrorMaterial,INT* NumPasses)
{
	// TODO: FOpenGLCompiler's walk, see MetalDrv.h. One pass, like OpenGLDrv.
	if( NumPasses )
		*NumPasses = 1;
}

void FMetalRenderInterface::SetZBias(INT ZBias)
{
	CurrentState->ZBias = ZBias;
}

int FMetalRenderInterface::LockDynBuffer(BYTE** OutBuffer,int NumVerts,int Stride,DWORD ComponentFlags)
{
	// Callers write into the buffer before they draw, so it must be real memory even while draws are dropped.
	if( DynamicScratch.Num() < NumVerts * Stride )
		DynamicScratch.Add(NumVerts * Stride - DynamicScratch.Num());
	*OutBuffer = &DynamicScratch(0);
	return 0;
}
