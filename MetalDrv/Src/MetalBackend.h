// The Metal side of MetalDrv, behind plain C++ types. MetalBackend.mm is Objective-C++ and never sees the
// engine headers, whose -fshort-wchar, 4-byte packing and NULL break the Apple frameworks, and the engine
// side never sees Metal. Everything crosses as opaque handles, ints, floats and byte pointers.

#ifndef HEADER_METALBACKEND
#define HEADER_METALBACKEND

struct SDL_Window;
struct FMetalBackend;

// Creates the device, the queue and the CAMetalLayer of the window, which needs SDL_WINDOW_METAL.
// Name receives the GPU's name. NULL when the window has no Metal view or the Mac has no Metal device.
FMetalBackend* MetalCreate(SDL_Window* Window,char* Name,int NameSize);
void MetalDestroy(FMetalBackend* B);

// Without vsync the layer presents as soon as a frame is done. With LowLatency only one frame is in
// flight, the CPU waits for the GPU like OpenGLDrv's ReduceMouseLag fence, otherwise two are.
void MetalSetPresentMode(FMetalBackend* B,bool VSync,bool LowLatency);

// Waits for a free frame slot and takes the layer's next drawable at the window's pixel size, which
// Width and Height receive. False when there is none to draw into, like a minimised window.
bool MetalBeginFrame(FMetalBackend* B,int* Width,int* Height);
// Clears the parts asked for. Before the first draw of a pass it becomes the pass's load action, later
// it is drawn.
void MetalClear(FMetalBackend* B,bool Color,float R,float G,float Bl,float A,bool Depth,float DepthValue);
void MetalSetViewport(FMetalBackend* B,int X,int Y,int Width,int Height);
// Ends the open pass, presents the drawable and commits the frame.
void MetalEndFrame(FMetalBackend* B);
// Blocks until the GPU finished all committed work, before resources go away.
void MetalWaitIdle(FMetalBackend* B);

#endif
