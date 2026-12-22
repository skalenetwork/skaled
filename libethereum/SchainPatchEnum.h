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
    InvalidTransactionFormatPatch,
    CurrentBlockRandomPatch,
    GroupIndexInitPatch,
    LondonForkPatch,
    ContractCreationReadOnlyPatch,
    ParisForkPatch,  // EIP-3675 + EIP-4399
    MlDsaPrecompilePatch,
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
