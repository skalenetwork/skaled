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
    ShanghaiForkPatch,  // EIP-3651 + EIP-3855 + EIP-3860 + EIP-4895
    CancunForkPatch,    // EIP-1153 + EIP-4788 + EIP-4844 + EIP-5656 + EIP-6780 + EIP-7516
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
