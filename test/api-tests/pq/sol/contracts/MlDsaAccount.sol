// SPDX-License-Identifier: MIT
pragma solidity ^0.8.21;

// Smart account owned by an ML-DSA key (docs/features/mldsa-precompiles.md). It stores the hash of
// the public key; the caller supplies the key with every signature.
contract MlDsaAccount {
    bytes32 private constant EXECUTE_TYPEHASH = keccak256(
        "Execute(uint256 chainId,address account,uint256 nonce,address to,uint256 value,"
        "bytes32 dataHash)"
    );
    bytes32 private constant MESSAGE_TYPEHASH =
        keccak256("Message(uint256 chainId,address account,bytes32 hash)");
    bytes4 private constant ERC1271_VALID = 0x1626ba7e;
    bytes4 private constant ERC1271_INVALID = 0xffffffff;

    address public immutable verifier;
    uint256 public immutable publicKeySize;
    uint256 public immutable signatureSize;

    bytes32 public ownerKeyHash;
    uint256 public nonce;

    event Executed(uint256 indexed nonce, address indexed to, uint256 value);
    event KeyRotated(bytes32 keyHash);

    error UnknownVerifier();
    error BadSizes();
    error NotOwner();
    error BadSignature();
    error NotSelf();

    constructor(address verifier_, bytes32 ownerKeyHash_) {
        if (verifier_ == address(0x1012)) {
            (publicKeySize, signatureSize) = (1312, 2420);
        } else if (verifier_ == address(0x1013)) {
            (publicKeySize, signatureSize) = (1952, 3309);
        } else if (verifier_ == address(0x1014)) {
            (publicKeySize, signatureSize) = (2592, 4627);
        } else {
            revert UnknownVerifier();
        }
        verifier = verifier_;
        ownerKeyHash = ownerKeyHash_;
    }

    receive() external payable {}

    // The 32-byte message the owner signs to authorize the next call.
    function executeDigest(address to, uint256 value, bytes calldata data)
        public view returns (bytes32)
    {
        return keccak256(abi.encode(
            EXECUTE_TYPEHASH, block.chainid, address(this), nonce, to, value, keccak256(data)
        ));
    }

    // The 32-byte message the owner signs to approve hash through ERC-1271.
    function messageDigest(bytes32 hash) public view returns (bytes32) {
        return keccak256(abi.encode(MESSAGE_TYPEHASH, block.chainid, address(this), hash));
    }

    function execute(
        address to,
        uint256 value,
        bytes calldata data,
        bytes calldata publicKey,
        bytes calldata signature
    ) external returns (bytes memory result) {
        if (publicKey.length != publicKeySize || signature.length != signatureSize) {
            revert BadSizes();
        }
        if (keccak256(publicKey) != ownerKeyHash) {
            revert NotOwner();
        }
        bytes32 digest = executeDigest(to, value, data);
        if (!verified(abi.encodePacked(publicKey, signature, digest))) {
            revert BadSignature();
        }

        emit Executed(nonce++, to, value);
        bool success;
        (success, result) = to.call{value: value}(data);
        if (!success) {
            assembly {
                revert(add(result, 0x20), mload(result))
            }
        }
    }

    function rotateKey(bytes32 keyHash) external {
        if (msg.sender != address(this)) {
            revert NotSelf();
        }
        ownerKeyHash = keyHash;
        emit KeyRotated(keyHash);
    }

    // ERC-1271; keyAndSignature is publicKey || signature over messageDigest(hash).
    function isValidSignature(bytes32 hash, bytes calldata keyAndSignature)
        external view returns (bytes4)
    {
        bool valid = keyAndSignature.length == publicKeySize + signatureSize
            && keccak256(keyAndSignature[:publicKeySize]) == ownerKeyHash
            && verified(abi.encodePacked(keyAndSignature, messageDigest(hash)));
        return valid ? ERC1271_VALID : ERC1271_INVALID;
    }

    // input is publicKey || signature || message.
    function verified(bytes memory input) private view returns (bool) {
        (bool success, bytes memory output) = verifier.staticcall(input);
        return success && output.length == 32 && abi.decode(output, (uint256)) == 1;
    }
}
