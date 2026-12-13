#pragma once
#include "CoreMinimal.h"
#include "Commandlets/Commandlet.h"
#include "CurveDumpCommandlet.generated.h"

UCLASS()
class UCurveDumpCommandlet : public UCommandlet
{
    GENERATED_BODY()

public:
    virtual int32 Main(const FString& Params) override;
};
