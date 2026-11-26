// Textures and buffers, as in OpenGLResource.cpp. Metal reads the engine's BGRA textures as they are.

#include "MetalDrv.h"
#include <squish.h>

FMetalResource::FMetalResource(UMetalRenderDevice* InRenDev,QWORD InCacheId)
:	RenDev(InRenDev), CacheId(InCacheId), CachedRevision(0)
{
	RenDev->Resources.Set(CacheId,this);
}

FMetalResource::~FMetalResource()
{
	RenDev->Resources.Remove(CacheId);
}

FMetalTextureResource::FMetalTextureResource(UMetalRenderDevice* InRenDev,QWORD InCacheId)
:	FMetalResource(InRenDev,InCacheId), Texture(NULL), Depth(NULL), Cube(0), Format(MPF_BGRA8), Width(0), Height(0), NumMips(0)
{}

FMetalTextureResource::~FMetalTextureResource()
{
	if( Texture )
		MetalReleaseTexture(Texture);
	if( Depth )
		MetalReleaseTexture(Depth);
}

void FMetalTextureResource::Allocate(UBOOL InCube,INT InFormat,INT InWidth,INT InHeight,INT InNumMips)
{
	if( Texture )
		MetalReleaseTexture(Texture);
	Cube	= InCube;
	Format	= InFormat;
	Width	= InWidth;
	Height	= InHeight;
	NumMips	= InNumMips;
	Texture	= MetalCreateTexture(RenDev->Backend,Cube != 0,(EMetalPixelFormat)Format,Width,Height,NumMips);
}

void FMetalTextureResource::Upload(INT Face,INT Level,FTexture* Source,INT SourceMip,ETextureFormat SourceFormat,INT MipWidth,INT MipHeight)
{
	if( !Source )
		return;

	if( IsDXTC(SourceFormat) )
	{
		INT Pitch = ((MipWidth + 3) / 4) * (SourceFormat == TEXF_DXT1 ? 8 : 16);
		INT Size = Pitch * ((MipHeight + 3) / 4);
		TArray<BYTE> Blocks(Size);
		appMemzero(&Blocks(0),Size);
		Source->GetTextureData(SourceMip,&Blocks(0),Pitch,SourceFormat);
		if( Format != MPF_BGRA8 )
		{
			MetalUploadTexture(Texture,Face,Level,0,0,MipWidth,MipHeight,&Blocks(0),Pitch);
			return;
		}
		// Static lightmaps have no UTexture to decompress them, so squish decodes every DXT texture. It writes RGBA.
		TArray<BYTE> Data(MipWidth * MipHeight * 4);
		squish::DecompressImage(&Data(0),MipWidth,MipHeight,&Blocks(0),SourceFormat == TEXF_DXT1 ? squish::kDxt1 : SourceFormat == TEXF_DXT3 ? squish::kDxt3 : squish::kDxt5);
		for( INT i=0; i<MipWidth*MipHeight; i++ )
			Exchange(Data(i * 4),Data(i * 4 + 2));
		MetalUploadTexture(Texture,Face,Level,0,0,MipWidth,MipHeight,&Data(0),MipWidth * 4);
		return;
	}

	TArray<BYTE> Data(MipWidth * MipHeight * 4);
	appMemzero(&Data(0),Data.Num());
	if( SourceFormat == TEXF_L8 || SourceFormat == TEXF_RGB8 )
	{
		BYTE* Raw = (BYTE*)Source->GetRawTextureData(SourceMip);
		for( INT i=0; Raw && i<MipWidth*MipHeight; i++ )
		{
			BYTE* Pixel = &Data(i * 4);
			if( SourceFormat == TEXF_L8 )
				Pixel[0] = Pixel[1] = Pixel[2] = Raw[i];
			else
				appMemcpy(Pixel,&Raw[i * 3],3);
			Pixel[3] = 255;
		}
		Source->UnloadRawTextureData(SourceMip);
	}
	else
	{
		// The engine only converts these to RGBA8, which it lays out as BGRA.
		if( SourceFormat != TEXF_RGBA8 && SourceFormat != TEXF_P8 && SourceFormat != TEXF_G16 )
			debugf(NAME_Warning,TEXT("MetalDrv: Texture format %i is not supported"),(INT)SourceFormat);
		Source->GetTextureData(SourceMip,&Data(0),MipWidth * 4,TEXF_RGBA8);
	}
	MetalUploadTexture(Texture,Face,Level,0,0,MipWidth,MipHeight,&Data(0),MipWidth * 4);
}

void FMetalTextureResource::Cache(FBaseTexture* Source)
{
	guard(FMetalTextureResource::Cache);

	INT SourceWidth		= Source->GetWidth(),
		SourceHeight	= Source->GetHeight();
	CachedRevision = Source->GetRevision();

	// Drawn into with depth of its own, and read like any texture afterwards. Metal keeps it top down like D3D.
	if( Source->GetRenderTargetInterface() )
	{
		if( Texture && Depth && Width == SourceWidth && Height == SourceHeight )
			return;
		if( Texture )
			MetalReleaseTexture(Texture);
		if( Depth )
			MetalReleaseTexture(Depth);
		Cube	= 0;
		Format	= MPF_BGRA8;
		Width	= SourceWidth;
		Height	= SourceHeight;
		NumMips	= 1;
		Texture	= MetalCreateTarget(RenDev->Backend,MPF_BGRA8,Width,Height,1);
		Depth	= MetalCreateTarget(RenDev->Backend,MPF_Depth,Width,Height,1);
		return;
	}

	if( FCompositeTexture* Composite = Source->GetCompositeTextureInterface() )
	{
		if( !Texture || Width != SourceWidth || Height != SourceHeight )
		{
			Allocate(0,MPF_BGRA8,SourceWidth,SourceHeight,1);
			ChildRevisions.Empty();
		}
		while( ChildRevisions.Num() < Composite->GetNumChildren() )
			ChildRevisions.AddItem(INDEX_NONE);
		for( INT i=0; i<Composite->GetNumChildren(); i++ )
		{
			INT			X, Y;
			FTexture*	Child = Composite->GetChild(i,&X,&Y);
			if( !Child || ChildRevisions(i) == Child->GetRevision() )
				continue;
			ChildRevisions(i) = Child->GetRevision();
			INT ChildWidth = Child->GetWidth(), ChildHeight = Child->GetHeight();
			TArray<BYTE> Data(ChildWidth * ChildHeight * 4);
			Child->GetTextureData(0,&Data(0),ChildWidth * 4,TEXF_RGBA8);
			MetalUploadTexture(Texture,0,0,X,Y,ChildWidth,ChildHeight,&Data(0),ChildWidth * 4);
		}
		return;
	}

	FCubemap*		Cubemap		= Source->GetCubemapInterface();
	FTexture*		Plain		= Source->GetTextureInterface();
	ETextureFormat	SourceFormat = Source->GetFormat();
	INT				NumSourceMips = Source->GetNumMips(),
					FirstMip	= Source->GetFirstMip();

	// Metal's limit on Apple GPUs.
	while( FirstMip < NumSourceMips - 1 && Max(SourceWidth >> FirstMip,SourceHeight >> FirstMip) > 16384 )
		FirstMip++;
	INT	TopWidth	= Max(1,SourceWidth >> FirstMip),
		TopHeight	= Max(1,SourceHeight >> FirstMip),
		Levels		= Max(1,NumSourceMips - FirstMip),
		MaxLevels	= 1;
	while( Max(TopWidth,TopHeight) >> MaxLevels )
		MaxLevels++;
	Levels = Min(Levels,MaxLevels);

	// Whole blocks on the top level, like OpenGLDrv, other sizes are decompressed.
	UBOOL	Compressed = IsDXTC(SourceFormat) && RenDev->SupportsBC && TopWidth % 4 == 0 && TopHeight % 4 == 0;
	INT		NewFormat = !Compressed ? MPF_BGRA8 : SourceFormat == TEXF_DXT1 ? MPF_BC1 : SourceFormat == TEXF_DXT3 ? MPF_BC2 : MPF_BC3;
	UBOOL	NewCube = Cubemap != NULL;
	if( !Texture || Cube != NewCube || Format != NewFormat || Width != TopWidth || Height != TopHeight || NumMips != Levels )
		Allocate(NewCube,NewFormat,TopWidth,TopHeight,Levels);

	for( INT Level=0; Level<Levels; Level++ )
	{
		INT MipWidth = Max(1,TopWidth >> Level), MipHeight = Max(1,TopHeight >> Level);
		if( Cubemap )
			for( INT Face=0; Face<6; Face++ )
				Upload(Face,Level,Cubemap->GetFace(Face),FirstMip + Level,SourceFormat,MipWidth,MipHeight);
		else
			Upload(0,Level,Plain,FirstMip + Level,SourceFormat,MipWidth,MipHeight);
	}

	unguard;
}

FMetalVertexStream::FMetalVertexStream(UMetalRenderDevice* InRenDev,QWORD InCacheId)
:	FMetalResource(InRenDev,InCacheId), Buffer(NULL), Size(-1), TransientBuffer(NULL), TransientOffset(0), TransientFrame(0), ChangedFrame(0), Transient(0)
{}

FMetalVertexStream::~FMetalVertexStream()
{
	if( Buffer )
		MetalReleaseBuffer(Buffer);
}

// A new buffer for every revision, the GPU may still read the old one. Streams that change every frame,
// like skinned meshes, go through SetDynamicStream instead.
void FMetalVertexStream::Cache(FVertexStream* Source)
{
	if( Buffer )
		MetalReleaseBuffer(Buffer);
	Size	= Source->GetSize();
	Buffer	= MetalCreateBuffer(RenDev->Backend,Size);
	if( Size > 0 )
		Source->GetStreamData(MetalBufferContents(Buffer));
	CachedRevision = Source->GetRevision();
}

FMetalIndexBuffer::FMetalIndexBuffer(UMetalRenderDevice* InRenDev,QWORD InCacheId)
:	FMetalResource(InRenDev,InCacheId), Buffer(NULL), Size(-1)
{}

FMetalIndexBuffer::~FMetalIndexBuffer()
{
	if( Buffer )
		MetalReleaseBuffer(Buffer);
}

void FMetalIndexBuffer::Cache(FIndexBuffer* Source)
{
	if( Buffer )
		MetalReleaseBuffer(Buffer);
	Size	= Source->GetSize();
	Buffer	= MetalCreateBuffer(RenDev->Backend,Size);
	if( Size > 0 )
		Source->GetContents(MetalBufferContents(Buffer));
	CachedRevision = Source->GetRevision();
}
