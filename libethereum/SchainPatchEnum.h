#ifndef SCHAINPATCHENUM_H
#define SCHAINPATCHENUM_H

#include <stdexcept>
#include <string>

enum class SchainPatchEnum {
    RevertableFSPatch,
    PrecompiledConfigPatch,
    PowCheckPatch,
    CorrectForkInPowPatch,
    ContractStorageZeroValuePatch,
    PushZeroPatch,
    ContractStoragePatch,
    StorageDestructionPatch,
    SkipInvalidTransactionsPatch,
    VerifyDaSigsPatch,
    FastConsensusPatch,
    BerlinForkPatch,
    EIP1559TransactionsPatch,
    VerifyBlsSyncPatch,
    FlexibleDeploymentPatch,
    ExternalGasPatch,
    ClearPartialReceiptsPatch,
    SingleStateCommitPerBlockPatch,
    SingleCommitSelfDestructPatch,
    InvalidTransactionFormatPatch,
    CurrentBlockRandomPatch,
    GroupIndexInitPatch,
    LondonForkPatch,
    ContractCreationReadOnlyPatch,
    ParisForkPatch,  // EIP-3675 + EIP-4399
    MlDsaPrecompilePatch,
    ShanghaiForkPatch,  // EIP-3651 + EIP-3855 + EIP-3860 + EIP-4895
    ProtocolHardeningV1Patch,
#ifdef BITE
    Bite2Patch,
    DecryptedTxFieldsPatch,
    DecryptedTxFieldsLegacyStartPatch,
#endif  // BITE
#ifdef FAIR
    DisableSelfDestructPatch,
#endif
    PatchesCount
};

extern SchainPatchEnum getEnumForPatchName( const std::string& _patchName );
extern std::string getPatchNameForEnum( SchainPatchEnum enumValue );


#endif  // SCHAINPATCHENUM_H
