// Copyright 2026 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#include "MoonraySceneIndexPlugin.h"
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/sceneIndexPluginRegistry.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/dependencyForwardingSceneIndex.h>
#include <pxr/imaging/hdsi/implicitSurfaceSceneIndex.h>
#include <pxr/imaging/hdsi/lightLinkingSceneIndex.h>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

TF_DECLARE_REF_PTRS(_InvalidatingSceneIndex);

// Passes its input through, and lets the render delegate mark prims dirty
class _InvalidatingSceneIndex : public HdSingleInputFilteringSceneIndexBase
{
public:
    static _InvalidatingSceneIndexRefPtr New(const HdSceneIndexBaseRefPtr& input)
    { return TfCreateRefPtr(new _InvalidatingSceneIndex(input)); }

    HdSceneIndexPrim GetPrim(const SdfPath& path) const override
    { return _GetInputSceneIndex()->GetPrim(path); }
    SdfPathVector GetChildPrimPaths(const SdfPath& path) const override
    { return _GetInputSceneIndex()->GetChildPrimPaths(path); }

    void MarkDirty(const HdSceneIndexObserver::DirtiedPrimEntries& entries)
    { _SendPrimsDirtied(entries); }

protected:
    void _PrimsAdded(const HdSceneIndexBase&, const HdSceneIndexObserver::AddedPrimEntries& entries) override
    { _SendPrimsAdded(entries); }
    void _PrimsRemoved(const HdSceneIndexBase&, const HdSceneIndexObserver::RemovedPrimEntries& entries) override
    { _SendPrimsRemoved(entries); }
    void _PrimsDirtied(const HdSceneIndexBase&, const HdSceneIndexObserver::DirtiedPrimEntries& entries) override
    { _SendPrimsDirtied(entries); }

private:
    explicit _InvalidatingSceneIndex(const HdSceneIndexBaseRefPtr& input)
        : HdSingleInputFilteringSceneIndexBase(input) {}
};

_InvalidatingSceneIndexRefPtr
_FindInvalidatingSceneIndex(const HdSceneIndexBaseRefPtr& sceneIndex)
{
    if (auto found = TfDynamic_cast<_InvalidatingSceneIndexRefPtr>(sceneIndex)) return found;
    std::vector<HdSceneIndexBaseRefPtr> inputs;
    if (const auto* encapsulating = dynamic_cast<const HdEncapsulatingSceneIndexBase*>(get_pointer(sceneIndex))) {
        inputs = encapsulating->GetEncapsulatedScenes();
    }
    if (const auto filtering = TfDynamic_cast<HdFilteringSceneIndexBaseRefPtr>(sceneIndex)) {
        for (const auto& input : filtering->GetInputScenes()) inputs.push_back(input);
    }
    for (const auto& input : inputs) {
        if (auto found = _FindInvalidatingSceneIndex(input)) return found;
    }
    return nullptr;
}

}

bool
MoonrayMarkPrimsDirty(const HdRenderIndex& renderIndex,
                      const HdSceneIndexObserver::DirtiedPrimEntries& entries)
{
    const auto sceneIndex = _FindInvalidatingSceneIndex(renderIndex.GetTerminalSceneIndex());
    if (!sceneIndex) return false;
    sceneIndex->MarkDirty(entries);
    return true;
}

TF_DEFINE_PRIVATE_TOKENS(
    _tokens,
    ((sceneIndexPluginName, "MoonraySceneIndexPlugin"))
);

TF_REGISTRY_FUNCTION_WITH_TAG(TfType, MoonraySceneIndexPlugin)
{
    HdSceneIndexPluginRegistry::Define<MoonraySceneIndexPlugin>();
}

TF_REGISTRY_FUNCTION_WITH_TAG(HdSceneIndexPlugin, MoonraySceneIndexPlugin)
{
    const HdSceneIndexPluginRegistry::InsertionPhase insertionPhase = 0;

    // convert all implicit geometry to meshes
    HdDataSourceBaseHandle const toMesh =
        HdRetainedTypedSampledDataSource<TfToken>::New(
            HdsiImplicitSurfaceSceneIndexTokens->toMesh);

    HdContainerDataSourceHandle const inputArgs =
        HdRetainedContainerDataSource::New(
            HdPrimTypeTokens->sphere, toMesh,
            HdPrimTypeTokens->cube, toMesh,
            HdPrimTypeTokens->cone, toMesh,
            HdPrimTypeTokens->cylinder, toMesh,
            HdPrimTypeTokens->capsule, toMesh,
            HdPrimTypeTokens->plane, toMesh);

    // both delegates: the Arras one ("Moonray") and the in-process one ("Moonray (debug)", see
    // plugin/hd_moonray_debug/plugInfo.json) - without it the debug delegate drops implicit surfaces
    for (const char* rendererDisplayName : {"Moonray", "Moonray (debug)"}) {
        HdSceneIndexPluginRegistry::GetInstance().RegisterSceneIndexForRenderer(
            rendererDisplayName,
            _tokens->sceneIndexPluginName,
            inputArgs,
            insertionPhase,
            HdSceneIndexPluginRegistry::InsertionOrderAtStart);
    }
}

HdSceneIndexBaseRefPtr
MoonraySceneIndexPlugin::_AppendSceneIndex(
    const HdSceneIndexBaseRefPtr &inputScene,
    const HdContainerDataSourceHandle &inputArgs)
{
    return _InvalidatingSceneIndex::New(
            HdDependencyForwardingSceneIndex::New(
                HdsiLightLinkingSceneIndex::New(
                    HdsiImplicitSurfaceSceneIndex::New(inputScene, inputArgs),
                    HdContainerDataSourceHandle())));
}

PXR_NAMESPACE_CLOSE_SCOPE