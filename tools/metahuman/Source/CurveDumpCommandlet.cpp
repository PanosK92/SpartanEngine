#include "CurveDumpCommandlet.h"
#include "GroomAsset.h"
#include "Engine/Texture2D.h"
#include "ImageUtils.h"
#include "HairDescription.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Modules/ModuleManager.h"

IMPLEMENT_PRIMARY_GAME_MODULE(FDefaultGameModuleImpl, StrandExport, "StrandExport");

int32 UCurveDumpCommandlet::Main(const FString& Params)
{
    const FString base = TEXT("/MetaHumanCharacter/Optional/Grooms/GroomAssets/");
    const FString dir = FPaths::ProjectDir();
    TArray<FString> assets;
    if (!FFileHelper::LoadFileToStringArray(assets, *(dir / TEXT("assets.txt"))))
        return 1;

    for (const FString& path : assets)
    {
        const FString name = FPaths::GetCleanFilename(path);
        const FString object = base + path + TEXT("/") + name + TEXT(".") + name;
        UGroomAsset* groom = LoadObject<UGroomAsset>(nullptr, *object);
        if (!groom)
            return 1;

        const FHairDescription desc = groom->GetHairDescription();
        const auto pos = desc.VertexAttributes().GetAttributesRef<FVector3f>(HairAttribute::Vertex::Position);
        const auto counts = desc.StrandAttributes().GetAttributesRef<int32>(HairAttribute::Strand::VertexCount);
        const auto guides = desc.StrandAttributes().GetAttributesRef<int32>(HairAttribute::Strand::Guide);
        const auto uv = desc.StrandAttributes().GetAttributesRef<FVector2f>(HairAttribute::Strand::RootUV);
        const auto width = desc.VertexAttributes().GetAttributesRef<float>(HairAttribute::Vertex::Width);
        if (!pos.IsValid() || !counts.IsValid() || !uv.IsValid() || !desc.GetNumStrands())
            return 1;

        UE_LOG(LogTemp, Display, TEXT("Exporting %s, %d strands"), *name, desc.GetNumStrands());
        TUniquePtr<FArchive> file(IFileManager::Get().CreateFileWriter(*(dir / (name + TEXT(".curves")))));
        if (!file)
            return 1;

        int32 start = 0;
        for (int32 i = 0; i < desc.GetNumStrands(); ++i)
        {
            FStrandID id(i);
            int32 count = counts[id];
            if (!guides.IsValid() || guides[id] != 1)
            {
                FVector2f root = uv[id];
                *file << count << root;
                for (int32 j = 0; j < count; ++j)
                {
                    FVertexID v(start + j);
                    FVector3f p = pos[v];
                    float w = width.IsValid() ? width[v] : 0.0f;
                    *file << p << w;
                }
            }
            start += count;
        }
        if (!file->Close())
            return 1;
    }
    // Keep the source normal data at its authored resolution. The engine
    // imports these as linear texture data alongside the base face normal.
    const TCHAR* layers[] = {
        TEXT("T_SkinMicro3_N"),
        TEXT("Scalable_Normals/T_Pores_Nose_Normal3C"),
        TEXT("Scalable_Normals/T_Pores_PoreMask")
    };
    for (const TCHAR* asset : layers)
    {
        const FString name = FPaths::GetCleanFilename(asset);
        const FString path = FString(TEXT("/MetaHumanCharacter/Lookdev_UHM/Skin/Textures/")) + asset + TEXT(".") + name;
        UTexture2D* texture = LoadObject<UTexture2D>(nullptr, *path);
        FImage image;
        if (!texture || !FImageUtils::GetTexture2DSourceImage(texture, image) ||
            !FImageUtils::SaveImageByExtension(*(dir / (name + TEXT(".png"))), image))
            return 1;
    }
    return 0;
}
