#pragma once
#include "Scene/Images.h"

class CTheoraSurface;
class CAviPlayerCustom;

namespace dx12
{
void UploadVideo(ID3DTexture2D* surface, CTheoraSurface& video);
void UploadVideo(ID3DTexture2D* surface, CAviPlayerCustom& video);
bool EnsureTextureLoaded(CTexture& texture);
ID3DBaseTexture* LoadMaterialImage(LPCSTR name, u32& size, std::unique_ptr<scene::StagedImage>* staged);
ID3DBaseTexture* ReadMaterialDds(char* path, IReader* reader, u32 length, u32& size,
    std::unique_ptr<scene::StagedImage>* staged);
}
