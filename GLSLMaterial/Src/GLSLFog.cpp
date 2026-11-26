// What the volumetric fog of GLSLPostProcess.cpp needs from the CPU: the lights it scatters and their
// shadows. The maps bake lighting only on surfaces, so the shadows in the air are traced against the
// collision the lighting was built from, with the lighting builder's flags. They skip the skybox and
// follow bShadowCast like the baked shadows. Moved from OpenGLDrv unchanged, but for the textures,
// which the device keeps, see FGLSLFogHost.

#include "GLSLMaterial.h"

#define SHADOW_TRACE (TRACE_ShadowCast | TRACE_Level | TRACE_Actors)
#define SUN_TEXEL 128.f

static const INT	NumTiles = FOG_ATLAS_TILES * FOG_ATLAS_TILES,
					NoCell = MAXINT;
static const FLOAT	Unlit = 65000.f;

// The direction an octahedral map texel stands for, the shader's Oct() inverted.
static FVector OctDirection(INT X,INT Y)
{
	FLOAT	U = (X + 0.5f) / FOG_TILE * 2.f - 1.f,
			V = (Y + 0.5f) / FOG_TILE * 2.f - 1.f;
	FVector	D(U,V,1.f - Abs(U) - Abs(V));
	if( D.Z < 0.f )
		D = FVector((1.f - Abs(V)) * (U >= 0.f ? 1.f : -1.f),(1.f - Abs(U)) * (V >= 0.f ? 1.f : -1.f),D.Z);
	return D.SafeNormal();
}

static void SunBasis(const FVector& Axis,FVector& U,FVector& V)
{
	U = (Axis ^ (Abs(Axis.Z) < 0.9f ? FVector(0,0,1) : FVector(1,0,0))).SafeNormal();
	V = Axis ^ U;
}

FGLSLFog::FGLSLFog()
:	FogTime(0.0)
{
	appMemzero(&FogLights,sizeof(FogLights));
	Flush();
}

void FGLSLFog::Flush()
{
	appMemzero(ShadowTiles,sizeof(ShadowTiles));
	for( INT i=0; i<FOG_SUN_SIZE * FOG_SUN_SIZE; i++ )
	{
		SunCells[i][0] = SunCells[i][1] = NoCell;
		SunPending[i] = 0;
		SunTexels[i] = Unlit;
	}
	ShadowLevel = NULL;
	SunDirection = FVector(0,0,0);
}

// Where the sun's shadow begins on the map line of cell I,J: points further toward the sun are lit.
// The line comes down from the sun's side until it leaves the solid around the sky, then the trace
// on toward the ground finds the first surface the sunlight meets. Starting below the terrain would
// see nothing, it does not block traces from beneath.
FLOAT FGLSLFog::TraceSunCell(ULevel* Level,INT I,INT J,FLOAT CameraS)
{
	FVector	Axis = SunDirection, U, V;
	SunBasis(Axis,U,V);
	FVector	Base = U * ((I + 0.5f) * SUN_TEXEL) + V * ((J + 0.5f) * SUN_TEXEL);
	for( FLOAT S=CameraS + 16384.f; S>CameraS - 16384.f; S-=1024.f )
	{
		FVector			P = Base + Axis * S;
		FCheckResult	Hit(1.f);
		if( !Level->Model->PointCheck(Hit,NULL,P,FVector(0,0,0),0) )
			continue;
		if( Level->SingleLineCheck(Hit,NULL,P - Axis * 32768.f,P,SHADOW_TRACE) )
			return -Unlit;
		return S - Hit.Time * 32768.f;
	}
	return Unlit;
}

// The selected lights' tiles get the first half of the budget, the sun cells nearest the camera the
// rest, so neither starves the other.
void FGLSLFog::TraceShadows(FGLSLFogHost& Host,ULevel* Level,const FVector& Camera)
{
	DOUBLE	Start = appSeconds(),
			Deadline = Start + 0.00075;
	FLOAT Row[FOG_TILE];
	for( INT i=0; i<FogLights.NumLights && appSeconds() < Deadline; i++ )
	{
		INT Tile = appRound(FogLights.Color[i].W);
		if( Tile < 0 )
			continue;
		FShadowTile& T = ShadowTiles[Tile];
		for( ; T.Rows < FOG_TILE && appSeconds() < Deadline; T.Rows++ )
		{
			for( INT X=0; X<FOG_TILE; X++ )
			{
				FVector			Dir = OctDirection(X,T.Rows);
				FCheckResult	Hit(1.f);
				Level->SingleLineCheck(Hit,NULL,T.Position + Dir * T.Radius,T.Position + Dir * 4.f,SHADOW_TRACE);
				Row[X] = (4.f + Hit.Time * (T.Radius - 4.f)) / T.Radius;
			}
			Host.UploadShadowRow(Tile % FOG_ATLAS_TILES * FOG_TILE,Tile / FOG_ATLAS_TILES * FOG_TILE + T.Rows,Row);
		}
	}

	if( FogLights.Sun.W == 0.f )
		return;
	Deadline = Start + 0.0015;
	FVector	U, V;
	SunBasis(SunDirection,U,V);
	INT		CI = appFloor((Camera | U) / SUN_TEXEL),
			CJ = appFloor((Camera | V) / SUN_TEXEL);
	FLOAT	CameraS = Camera | SunDirection;
	UBOOL	Changed = 0;
	// Rings outward from the camera, a cell that scrolled in is unlit until traced.
	for( INT R=0; R<=FOG_SUN_SIZE / 2; R++ )
		for( INT DJ=-R; DJ<=R; DJ++ )
			for( INT DI=-R; DI<=R; DI += (Abs(DJ) == R || R == 0) ? 1 : 2 * R )
			{
				if( DI == FOG_SUN_SIZE / 2 || DJ == FOG_SUN_SIZE / 2 )
					continue;
				INT	I = CI + DI, J = CJ + DJ,
					Slot = (J & (FOG_SUN_SIZE - 1)) * FOG_SUN_SIZE + (I & (FOG_SUN_SIZE - 1));
				if( SunCells[Slot][0] != I || SunCells[Slot][1] != J )
				{
					SunCells[Slot][0] = I;
					SunCells[Slot][1] = J;
					SunTexels[Slot] = Unlit;
					SunPending[Slot] = 1;
					Changed = 1;
				}
				if( SunPending[Slot] && appSeconds() < Deadline )
				{
					SunTexels[Slot] = TraceSunCell(Level,I,J,CameraS);
					SunPending[Slot] = 0;
					Changed = 1;
				}
			}
	if( Changed )
		Host.UploadSunMap(SunTexels);
}

// The sun and the FOG_LIGHTS lights that matter most to the view, among those in zones the camera can see.
// A light fades in once its shadows are traced and while it stays among them.
const FGLSLFogLights* FGLSLFog::PickFogLights(FGLSLFogHost& Host,UViewport* Viewport,const FMatrix& ViewWorldToCamera,const FMatrix& ViewCameraToScreen,const FPlane& ViewFog)
{
	DOUBLE	Now = appSeconds();
	ULevel*	Level = Viewport->Actor ? Viewport->Actor->XLevel : NULL;
	FGLSLFogLights& Out = FogLights;
	appMemzero(&Out,sizeof(Out));
	if( !Level )
		return &Out;

	if( ShadowLevel != Level )
	{
		Host.FlushShadows();
		ShadowLevel = Level;
	}

	FMatrix	CameraToWorld = FMatrix(ViewWorldToCamera).Inverse();
	FVector	Camera = CameraToWorld.TransformFVector(FVector(0,0,0));
	FLOAT	TanX = 1.f / ViewCameraToScreen.M[0][0],
			TanY = 1.f / ViewCameraToScreen.M[1][1];
	QWORD	Visible = 0;
	if( Level->Model && Level->Model->Leaves.Num() )
	{
		FPointRegion Region = Level->Model->PointRegion(Viewport->Actor->Level,Camera);
		if( Region.iLeaf != INDEX_NONE )
			Visible = Level->Model->Leaves(Region.iLeaf).VisibleZones;
	}

	// One more than the shader takes, the extra one's score is the cut-off.
	FDynamicLight	*Best[FOG_LIGHTS + 1], *Sun = NULL;
	FLOAT			Scores[FOG_LIGHTS + 1], SunBrightness = 0.f;
	INT				Count = 0;
	for( INT i=0; i<Level->Actors.Num(); i++ )
	{
		AActor* Actor = Level->Actors(i);
		if( !Actor || Actor->bDeleteMe || Actor->LightType == LT_None || Actor->LightEffect == LE_Negative )
			continue;
		// A spawned actor only lights while bDynamicLight or bLightChanged is on, a weapon keeps its pulsing flash light set between shots.
		if( !Actor->bDynamicLight && !Actor->bLightChanged && !Actor->bStatic && !Actor->bNoDelete )
			continue;
		// Alpha is not the light's strength, it holds how much of the light reached the last actor lit by it.
		FDynamicLight*	Light = Actor->GetLightRenderData();
		FLOAT			Brightness = Light->Color.X * 0.299f + Light->Color.Y * 0.587f + Light->Color.Z * 0.114f;
		if( Brightness <= 0.f )
			continue;
		if( Actor->LightEffect == LE_Sunlight )
		{
			if( Brightness > SunBrightness )
			{
				SunBrightness = Brightness;
				Sun = Light;
			}
			continue;
		}
		INT Zone = Actor->Region.ZoneNumber;
		if( Visible && !(Visible & ((QWORD)1 << Zone)) )
			continue;
		FVector	P = ViewWorldToCamera.TransformFVector(Light->Position);
		FLOAT	R = Light->Radius;
		if( P.Z < -R || Abs(P.X) - P.Z * TanX > R * appSqrt(1.f + TanX * TanX) || Abs(P.Y) - P.Z * TanY > R * appSqrt(1.f + TanY * TanY) )
			continue;
		FLOAT Score = Brightness * R * R / (P.SizeSquared() + Square(0.25f * R));
		if( Count > FOG_LIGHTS && Score <= Scores[FOG_LIGHTS] )
			continue;
		INT Slot = Count <= FOG_LIGHTS ? Count++ : FOG_LIGHTS;
		for( ; Slot > 0 && Scores[Slot - 1] < Score; Slot-- )
		{
			Best[Slot] = Best[Slot - 1];
			Scores[Slot] = Scores[Slot - 1];
		}
		Best[Slot] = Light;
		Scores[Slot] = Score;
	}

	if( Sun )
	{
		Out.Sun = FPlane(ViewWorldToCamera.TransformNormal(-Sun->Direction).SafeNormal(),1.f);
		Out.SunColor = FPlane(Sun->Color);
		if( SunDirection != -Sun->Direction.SafeNormal() )
		{
			SunDirection = -Sun->Direction.SafeNormal();
			for( INT j=0; j<FOG_SUN_SIZE * FOG_SUN_SIZE; j++ )
				SunCells[j][0] = NoCell;
		}
	}

	// A light dims as it nears the score of the first one left out, so it joins and leaves the list unseen.
	FLOAT Cut = Count > FOG_LIGHTS ? Scores[FOG_LIGHTS] : 0.f;
	Count = Min<INT>(Count,FOG_LIGHTS);

	// Static lights get a tile, the one they had or the least recently used.
	FLOAT				Ease = FogTime > 0.0 ? 1.f - appExp((FogTime - Now) / 0.2) : 1.f;
	TMap<AActor*,FLOAT>	Fades;
	FogTime = Now;
	for( INT i=0; i<Count; i++ )
	{
		FDynamicLight*	Light = Best[i];
		INT				Tile = -1;
		UBOOL			Ready = 1;
		if( Light->Actor->bStatic )
		{
			INT Oldest = 0;
			for( Tile=0; Tile<NumTiles; Tile++ )
			{
				FShadowTile& T = ShadowTiles[Tile];
				if( T.Light == Light->Actor && T.Position == Light->Position && T.Radius == Light->Radius )
					break;
				if( T.Used < ShadowTiles[Oldest].Used )
					Oldest = Tile;
			}
			if( Tile == NumTiles )
			{
				Tile = Oldest;
				FShadowTile& T = ShadowTiles[Tile];
				T.Light		= Light->Actor;
				T.Position	= Light->Position;
				T.Radius	= Light->Radius;
				T.Rows		= 0;
			}
			ShadowTiles[Tile].Used = Now;
			Ready = ShadowTiles[Tile].Rows == FOG_TILE;
		}
		FLOAT* Last = FogFades.Find(Light->Actor);
		FLOAT Fade = (Last ? *Last : 0.f) + ((Ready ? 1.f : 0.f) - (Last ? *Last : 0.f)) * Ease;
		Fades.Set(Light->Actor,Fade);
		Fade *= Cut > 0.f ? Min(Scores[i] / Cut - 1.f,1.f) : 1.f;

		BYTE Effect = Light->Actor->LightEffect;
		INT n = Out.NumLights++;
		Out.Position[n]	= FPlane(ViewWorldToCamera.TransformFVector(Light->Position),Light->Radius);
		Out.Color[n]	= FPlane(Light->Color * Fade,(FLOAT)Tile);
		Out.Spot[n]		= FPlane(ViewWorldToCamera.TransformNormal(Light->Direction).SafeNormal(),
			Effect == LE_Spotlight || Effect == LE_StaticSpot ? 1.f - Light->Actor->LightCone / 256.f : -1.f);
	}
	FogFades = Fades;

	// A thin haze everywhere, denser in zones with fog.
	Out.Fog = FPlane(ViewFog.X,ViewFog.Y,ViewFog.Z,1.f / 40000.f + (ViewFog.Z > 0.f ? 1.f / Max(ViewFog.Y,1.f) : 0.f));
	if( Out.Sun.W > 0.f )
	{
		FVector U, V;
		SunBasis(SunDirection,U,V);
		Out.SunU	= FPlane(ViewWorldToCamera.TransformNormal(U) / SUN_TEXEL,(Camera | U) / SUN_TEXEL);
		Out.SunV	= FPlane(ViewWorldToCamera.TransformNormal(V) / SUN_TEXEL,(Camera | V) / SUN_TEXEL);
		Out.SunAxis	= FPlane(ViewWorldToCamera.TransformNormal(SunDirection),Camera | SunDirection);
	}

	TraceShadows(Host,Level,Camera);
	return &Out;
}
