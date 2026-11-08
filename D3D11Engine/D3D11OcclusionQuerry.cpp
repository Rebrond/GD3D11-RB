#include "pch.h"
#include "D3D11OcclusionQuerry.h"
#include "Engine.h"
#include "D3D11GraphicsEngine.h"
#include "GothicAPI.h"
#include "zCBspTree.h"
#include "Toolbox.h"
#include "zCCamera.h"
#include "OcclusionFix.h"

// Delay to recheck visible objects for occlusion
const int VISIBLE_RECHECK_FRAME_DELAY = 1;

D3D11OcclusionQuerry::D3D11OcclusionQuerry() {
    FrameID = 0;
    LastCameraPosition = XMFLOAT3( 0, 0, 0 );
    HasLastCameraPosition = false;
}

D3D11OcclusionQuerry::~D3D11OcclusionQuerry() {
    for ( size_t i = 0; i < Predicates.size(); i++ ) {
        SAFE_RELEASE( Predicates[i] );
    }
}

/** Creates a new predication-object and returns its ID */
unsigned int D3D11OcclusionQuerry::AddPredicationObject() {
    D3D11GraphicsEngine* g = reinterpret_cast<D3D11GraphicsEngine*>(Engine::GraphicsEngine);

    HRESULT hr;
    Microsoft::WRL::ComPtr<ID3D11Predicate> p;
    
    // Create new predication-object
    D3D11_QUERY_DESC qd;
    qd.Query = D3D11_QUERY_OCCLUSION_PREDICATE;
    qd.MiscFlags = 0;
    LE( g->GetDevice()->CreatePredicate( &qd, p.GetAddressOf() ) );

    // Add to the end of the list and return its ID
    Predicates.push_back( p.Detach() );
    return Predicates.size() - 1;
}

/** Checks the BSP-Tree for visibility */
void D3D11OcclusionQuerry::DoOcclusionForBSP( BspInfo* root ) {
    if ( !root || !root->OriginalNode )
        return;

    D3D11GraphicsEngine* g = reinterpret_cast<D3D11GraphicsEngine*>(Engine::GraphicsEngine);

    // Check if this node has it's queryID
    if ( root->OcclusionInfo.QueryID == -1 ) {
        // Add new object
        root->OcclusionInfo.QueryID = AddPredicationObject();

        // Create the occlusion-mesh for the node
        CreateOcclusionNodeMeshFor( root );
    }

    // Check last frustum-culling state
    int clipFlags = 63;
    int fstate = zCCamera::GetCamera()->BBox3DInFrustum( root->OriginalNode->BBox3D, clipFlags );

    // If this node wasn't inside the frustum last frame, but got inside it this frame, just draw it
    // to reduce the popping in dialogs where the camera switches heavily between targets
    // This may introduce a little framedrop when the camera switches targets, but it has to be ok.
    if ( root->OcclusionInfo.LastCameraClipType == ZTCAM_CLIPTYPE_OUT && fstate != ZTCAM_CLIPTYPE_OUT ) {
        // Mark entire subtree visible
        MarkTreeVisible( root->Front, true );
        MarkTreeVisible( root->Back, true );

        root->OcclusionInfo.VisibleLastFrame = true;
        root->OcclusionInfo.LastVisitedFrameID = FrameID;
        // OcclusionFix: a query issued while off-screen must not hide it right after entry
        // (MarkTreeVisible does the same for the subtree)
        root->OcclusionInfo.InvisibleResults = 0;
        if ( OcclusionFix::Get().DiscardOnEntry() ) root->OcclusionInfo.DiscardResultsBefore = FrameID;

        // Save this for the next frame
        root->OcclusionInfo.LastCameraClipType = fstate;
        return;
    }

    // Save this
    root->OcclusionInfo.LastCameraClipType = fstate;

    // If the node wasn't visible last frame, we need to test it again
    // Invisible nodes need to be tested each frame in case they go visible
    // Visible nodes don't need to be tested every frame
    if ( !root->OcclusionInfo.VisibleLastFrame ||
        (root->OcclusionInfo.LastVisitedFrameID + VISIBLE_RECHECK_FRAME_DELAY <= FrameID && root->OcclusionInfo.VisibleLastFrame) ) {

        // Take those which have the camera inside as visible
        // Also make leafs which don't contain anything just visible so we can save the draw-call
        // (OcclusionFix BoxMargin: the same enlarged box as the test mesh)
        const float margin = OcclusionFix::Get().boxMargin;
        const XMFLOAT3 boxMin( root->OriginalNode->BBox3D.Min.x - margin, root->OriginalNode->BBox3D.Min.y - margin, root->OriginalNode->BBox3D.Min.z - margin );
        const XMFLOAT3 boxMax( root->OriginalNode->BBox3D.Max.x + margin, root->OriginalNode->BBox3D.Max.y + margin, root->OriginalNode->BBox3D.Max.z + margin );
        if ( Toolbox::PositionInsideBox( Engine::GAPI->GetCameraPosition(), boxMin, boxMax ) ||
            (root->IsEmpty() && root->OriginalNode->IsLeaf()) ) {
            DoOcclusionForBSP( root->Front );
            DoOcclusionForBSP( root->Back );

            root->OcclusionInfo.VisibleLastFrame = true;
            root->OcclusionInfo.LastVisitedFrameID = FrameID;
            return;
        }
        
        ID3D11Predicate* p = Predicates[root->OcclusionInfo.QueryID];
        
        // Query is done. Save the result!
        UINT32 data = 0;
        const bool resultReady = g->GetContext()->GetData( p, &data, sizeof( UINT32 ), D3D11_ASYNC_GETDATA_DONOTFLUSH ) == S_OK;
        if ( resultReady && root->OcclusionInfo.QueryIssuedFrame < root->OcclusionInfo.DiscardResultsBefore ) {
            // OcclusionFix: the query was issued before a camera cut / subtree reveal, its result
            // belongs to the old view: ignore it (the node stays as refreshed), issue a new one
            // (a hidden node, e.g. one marked hidden off-screen by RefreshSubtree, keeps its
            // subtree unvisited, as for any hidden node)
            root->OcclusionInfo.QueryInProgress = false;
            if ( root->OcclusionInfo.VisibleLastFrame ) {
                DoOcclusionForBSP( root->Front );
                DoOcclusionForBSP( root->Back );
            }
        } else if ( resultReady ) {
            const bool wasVisible = root->OcclusionInfo.VisibleLastFrame;
            // OcclusionFix HideAfter: hide only after this many "0 pixels" results in a row
            // (hideAfter = 1: the original, hidden on the first one)
            bool visible = data > 0; // data contains visible pixels of the object
            if ( visible ) {
                root->OcclusionInfo.InvisibleResults = 0;
            } else {
                if ( root->OcclusionInfo.InvisibleResults < 255 ) ++root->OcclusionInfo.InvisibleResults;
                // off-screen nodes hide on the first result (no flicker to avoid there; waiting
                // would keep their whole subtree queried for HideAfter frames)
                visible = root->OcclusionInfo.LastCameraClipType != ZTCAM_CLIPTYPE_OUT &&
                    root->OcclusionInfo.InvisibleResults < OcclusionFix::Get().hideAfter;
            }
            root->OcclusionInfo.VisibleLastFrame = visible;

            if ( !visible ) {
                // Mark entire subtree invisible and don't waste draw-calls for it
                MarkTreeVisible( root->Front, false );
                MarkTreeVisible( root->Back, false );
            } else {
                // OcclusionFix RevealSubtree: a node that comes back from hidden shows its whole
                // subtree now (children were marked hidden with it and would otherwise each wait
                // for their own query, one tree level per frame), with frustum states for the
                // current camera; they are tested again next frame.
                if ( !wasVisible && OcclusionFix::Get().revealSubtree ) {
                    RefreshSubtreeVisible( root->Front );
                    RefreshSubtreeVisible( root->Back );
                }
                // Try to check the next nodes as well
                DoOcclusionForBSP( root->Front );
                DoOcclusionForBSP( root->Back );
            }

            root->OcclusionInfo.QueryInProgress = false;
        } else {
            // Try to check the next nodes as well
            // (OcclusionFix: not below a hidden node while its result is pending, when the
            // refresh features that hide off-screen subtrees are on; otherwise as the original)
            const OcclusionFix::Settings& fix = OcclusionFix::Get();
            if ( root->OcclusionInfo.VisibleLastFrame || (!fix.revealSubtree && fix.cameraCutDistance <= 0.0f) ) {
                DoOcclusionForBSP( root->Front );
                DoOcclusionForBSP( root->Back );
            }
        }

        if ( !root->OcclusionInfo.QueryInProgress ) {
            // Issue the new query
            MeshInfo* mi = root->OcclusionInfo.NodeMesh;

            g->GetContext()->Begin( p );
            g->DrawVertexBufferIndexed( mi->MeshVertexBuffer, mi->MeshIndexBuffer, mi->Indices.size() );
            g->GetContext()->End( p );

            root->OcclusionInfo.QueryInProgress = true;
            root->OcclusionInfo.QueryIssuedFrame = FrameID;
        }

        root->OcclusionInfo.LastVisitedFrameID = FrameID;
    }
}

/** Begins the occlusion-checks */
void D3D11OcclusionQuerry::BeginOcclusionPass() {
    D3D11GraphicsEngine* g = reinterpret_cast<D3D11GraphicsEngine*>(Engine::GraphicsEngine);

    // Bind shaders and constant buffers
    g->SetupVS_ExMeshDrawCall();
    g->SetupVS_ExConstantBuffer();

    // Unbind not needed shaders
    g->GetContext()->PSSetShader( nullptr, nullptr, 0 );
    g->GetContext()->HSSetShader( nullptr, nullptr, 0 );
    g->GetContext()->DSSetSamplers( 0, 0, nullptr );
}

/** Ends the occlusion-checks */
void D3D11OcclusionQuerry::EndOcclusionPass() {

}

/** Advances the frame counter of this */
void D3D11OcclusionQuerry::AdvanceFrameCounter() {
    FrameID++;
}

/** Creates the occlusion-node-mesh for the specific bsp-node */
void D3D11OcclusionQuerry::CreateOcclusionNodeMeshFor( BspInfo* node ) {
    MeshInfo* mi = new MeshInfo;
    // OcclusionFix BoxMargin: the test box is larger on every side, so the node counts as visible
    // a little before it really is (hides the query result delay)
    const float m = OcclusionFix::Get().boxMargin;
    const zTBBox3D& bb = node->OriginalNode->BBox3D;
    float3 bbmin = float3( bb.Min.x - m, bb.Min.y - m, bb.Min.z - m );
    float3 bbmax = float3( bb.Max.x + m, bb.Max.y + m, bb.Max.z + m );
    float3 n3 = float3( 0, 0, 0 );
    float2 n2 = float2( 0, 0 );

    ExVertexStruct vx[8] = {
    {bbmin, n3, n2, n2, 0},								// front bot left 0
    {float3( bbmin.x, bbmin.y, bbmax.z ), n3, n2, n2, 0}, // back bot left 1
    {float3( bbmax.x, bbmin.y, bbmax.z ), n3, n2, n2, 0}, // back bot right 2
    {float3( bbmax.x, bbmin.y, bbmin.z ), n3, n2, n2, 0}, // front bot right 3
    {float3( bbmin.x, bbmax.y, bbmin.z ), n3, n2, n2, 0},	// front top left 4
    {float3( bbmin.x, bbmax.y, bbmax.z ), n3, n2, n2, 0}, // back top left 5
    {float3( bbmax.x, bbmax.y, bbmax.z ), n3, n2, n2, 0},	// back top right 6
    {float3( bbmax.x, bbmax.y, bbmin.z ), n3, n2, n2, 0} };// front top right 7

    VERTEX_INDEX idx[] = {
        // bottom
        0, 1, 2,
        0, 2, 3,

        // top
        4, 5, 6,
        4, 6, 7,

        // left
        1, 5, 4,
        1, 4, 0,

        // back
        1, 6, 5,
        1, 2, 6,

        // right
        3, 7, 6,
        3, 6, 2,

        // front
        0, 4, 7,
        0, 7, 3
    };

    // Create the buffers
    mi->Create( vx, sizeof( vx ) / sizeof( vx[0] ), idx, sizeof( idx ) / sizeof( idx[0] ) );

    node->OcclusionInfo.NodeMesh = mi;
}

void D3D11OcclusionQuerry::DebugVisualizeNodeMesh( MeshInfo* m, const XMFLOAT4& color ) {
    for ( unsigned int i = 0; i < m->Indices.size(); i += 3 ) {
        XMFLOAT3 tri[3];

        tri[0] = *m->Vertices[m->Indices[i]].Position.toXMFLOAT3();

        tri[1] = *m->Vertices[m->Indices[i + 1]].Position.toXMFLOAT3();

        tri[2] = *m->Vertices[m->Indices[i + 2]].Position.toXMFLOAT3();

        Engine::GraphicsEngine->GetLineRenderer()->AddLine( LineVertex( tri[0], color ), LineVertex( tri[1], color ) );
        Engine::GraphicsEngine->GetLineRenderer()->AddLine( LineVertex( tri[0], color ), LineVertex( tri[2], color ) );
        Engine::GraphicsEngine->GetLineRenderer()->AddLine( LineVertex( tri[1], color ), LineVertex( tri[2], color ) );

    }
}

/** Marks the entire subtree visible */
void D3D11OcclusionQuerry::MarkTreeVisible( BspInfo* root, bool visible ) {
    if ( !root || !root->OriginalNode )
        return;

    root->OcclusionInfo.LastVisitedFrameID = FrameID;
    root->OcclusionInfo.VisibleLastFrame = visible;
    if ( visible ) {
        root->OcclusionInfo.InvisibleResults = 0;
        // OcclusionFix: only called visible on frustum entry; older queries are from off-screen
        if ( OcclusionFix::Get().DiscardOnEntry() ) root->OcclusionInfo.DiscardResultsBefore = FrameID;
    }

    MarkTreeVisible( root->Front, visible );
    MarkTreeVisible( root->Back, visible );
}

/** OcclusionFix CameraCutDistance: old results belong to the old camera position after a jump */
void D3D11OcclusionQuerry::CheckCameraCut( BspInfo* root ) {
    const float cut = OcclusionFix::Get().cameraCutDistance;
    const XMFLOAT3 cam = Engine::GAPI->GetCameraPosition();
    if ( cut > 0.0f && HasLastCameraPosition ) {
        const float dx = cam.x - LastCameraPosition.x, dy = cam.y - LastCameraPosition.y, dz = cam.z - LastCameraPosition.z;
        if ( dx * dx + dy * dy + dz * dz > cut * cut )
            RefreshSubtreeVisible( root );
    }
    LastCameraPosition = cam;
    HasLastCameraPosition = true;
}

/** Subtree visible for this frame, with frustum states for the current camera (the vob collector
    uses LastCameraClipType instead of its own frustum test while occlusion is on). Not tested this
    frame (LastVisitedFrameID), queried again from the next frame. Used by CameraCutDistance (whole
    tree) and RevealSubtree. */
void D3D11OcclusionQuerry::RefreshSubtreeVisible( BspInfo* root ) {
    RefreshSubtree( root, 63 );
}

/** Hierarchical: clipFlags are the frustum planes the parent box still crosses (Gothic clears the
    bit of every plane a box is fully inside, 0 = fully inside, so children are IN without a test).
    A node outside the frustum is marked hidden and NOT descended (2026-11-08 fix: marking
    off-screen subtrees visible made the next HideAfter frames query the whole world tree, 7-24 ms
    mesh spikes in pairs). Hidden is what its query would find anyway; when it enters the view,
    DoOcclusionForBSP's frustum-entry path shows its subtree as in the original. */
void D3D11OcclusionQuerry::RefreshSubtree( BspInfo* root, int clipFlags ) {
    if ( !root || !root->OriginalNode )
        return;
    int flags = clipFlags;
    const int clip = flags ? zCCamera::GetCamera()->BBox3DInFrustum( root->OriginalNode->BBox3D, flags ) : ZTCAM_CLIPTYPE_IN;
    root->OcclusionInfo.LastCameraClipType = clip;
    root->OcclusionInfo.LastVisitedFrameID = FrameID;
    root->OcclusionInfo.DiscardResultsBefore = FrameID;  // queries issued before now belong to the old view
    if ( clip == ZTCAM_CLIPTYPE_OUT ) {
        root->OcclusionInfo.VisibleLastFrame = false;
        root->OcclusionInfo.InvisibleResults = 255;
        return;
    }
    root->OcclusionInfo.VisibleLastFrame = true;
    root->OcclusionInfo.InvisibleResults = 0;
    RefreshSubtree( root->Front, flags );
    RefreshSubtree( root->Back, flags );
}
