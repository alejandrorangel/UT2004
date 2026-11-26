// The GL side of the volumetric fog's shadows, GLSLFog.cpp traces them.

#include "OpenGLDrv.h"

void UOpenGLRenderDevice::FlushShadows()
{
	Fog.Flush();
	OcclusionHistoryValid = ScatterHistoryValid = IndirectHistoryValid = 0;
}

void UOpenGLRenderDevice::UploadShadowRow(INT X,INT Y,const FLOAT* Row)
{
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D,ShadowAtlas);
	GL.Textures[0] = (GLuint)-1;
	glTexSubImage2D(GL_TEXTURE_2D,0,X,Y,FOG_TILE,1,GL_RED,GL_FLOAT,Row);
}

void UOpenGLRenderDevice::UploadSunMap(const FLOAT* Texels)
{
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D,SunShadow);
	GL.Textures[0] = (GLuint)-1;
	glTexSubImage2D(GL_TEXTURE_2D,0,0,0,FOG_SUN_SIZE,FOG_SUN_SIZE,GL_RED,GL_FLOAT,Texels);
}

const FGLSLFogLights* UOpenGLRenderDevice::PickFogLights(UViewport* Viewport,const FMatrix& ViewWorldToCamera,const FMatrix& ViewCameraToScreen,const FPlane& ViewFog)
{
	if( !ShadowAtlas )
	{
		GLuint Textures[2];
		glGenTextures(2,Textures);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D,Textures[0]);
		glTexStorage2D(GL_TEXTURE_2D,1,GL_R16F,FOG_ATLAS_TILES * FOG_TILE,FOG_ATLAS_TILES * FOG_TILE);
		// Unfinished tiles are sampled with no weight, they must not hold NaNs.
		TArray<FLOAT> Clear;
		Clear.Add(Square(FOG_ATLAS_TILES * FOG_TILE));
		for( INT i=0; i<Clear.Num(); i++ )
			Clear(i) = 1.f;
		glTexSubImage2D(GL_TEXTURE_2D,0,0,0,FOG_ATLAS_TILES * FOG_TILE,FOG_ATLAS_TILES * FOG_TILE,GL_RED,GL_FLOAT,&Clear(0));
		glBindTexture(GL_TEXTURE_2D,Textures[1]);
		// Positions along the sun's axis need full precision, the shader fetches texels unfiltered.
		glTexStorage2D(GL_TEXTURE_2D,1,GL_R32F,FOG_SUN_SIZE,FOG_SUN_SIZE);
		glTexSubImage2D(GL_TEXTURE_2D,0,0,0,FOG_SUN_SIZE,FOG_SUN_SIZE,GL_RED,GL_FLOAT,Fog.SunTexels);
		GL.Textures[0] = (GLuint)-1;
		ShadowAtlas = Textures[0];
		SunShadow = Textures[1];
	}
	return Fog.PickFogLights(*this,Viewport,ViewWorldToCamera,ViewCameraToScreen,ViewFog);
}
