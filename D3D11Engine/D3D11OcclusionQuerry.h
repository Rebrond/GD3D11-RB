#pragma once
#include "pch.h"

/** This class can handle the occlusion-querrys for the BSP-Tree */
struct BspInfo;
struct MeshInfo;
class D3D11OcclusionQuerry {
public:
    D3D11OcclusionQuerry();
    ~D3D11OcclusionQuerry();

    /** Advances the frame counter of this */
    void AdvanceFrameCounter();

    /** Begins the occlusion-checks */
    void BeginOcclusionPass();

    /** Checks the BSP-Tree for visibility */
    void DoOcclusionForBSP( BspInfo* root );

    /** Ends the occlusion-checks */
    void EndOcclusionPass();

    /** Creates a new predication-object and returns its ID */
    unsigned int AddPredicationObject();

    /** Creates the occlusion-node-mesh for the specific bsp-node */
    void CreateOcclusionNodeMeshFor( BspInfo* node );

    /** OcclusionFix: marks the whole tree visible if the camera jumped since the last frame */
    void CheckCameraCut( BspInfo* root );
private:

    /** Marks the entire subtree visible */
    void MarkTreeVisible( BspInfo* root, bool visible );

    /** OcclusionFix CameraCutDistance / RevealSubtree: subtree visible with fresh frustum states */
    void RefreshSubtreeVisible( BspInfo* root );
    void RefreshSubtree( BspInfo* root, int clipFlags );

    void DebugVisualizeNodeMesh( MeshInfo* m, const XMFLOAT4& color );

    /** Simple box predicate */
    std::vector<ID3D11Predicate*> Predicates;

    /** Current frame */
    unsigned int FrameID;

    /** OcclusionFix CameraCutDistance */
    XMFLOAT3 LastCameraPosition;
    bool HasLastCameraPosition;
};

