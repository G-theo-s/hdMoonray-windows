// Copyright 2026 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#pragma once
#include <pxr/pxr.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/sceneIndexPlugin.h>

PXR_NAMESPACE_OPEN_SCOPE

class MoonraySceneIndexPlugin : public HdSceneIndexPlugin
{
public:
    MoonraySceneIndexPlugin() = default;

protected:
    HdSceneIndexBaseRefPtr _AppendSceneIndex(
        const HdSceneIndexBaseRefPtr &inputScene,
        const HdContainerDataSourceHandle &inputArgs) override;
    HdSceneIndexBaseRefPtr _AppendSceneIndex(
        const std::string &renderInstanceId,
        const HdSceneIndexBaseRefPtr &inputScene,
        const HdContainerDataSourceHandle &inputArgs) override
    { return _AppendSceneIndex(inputScene, inputArgs); }
};

/// Marks prims dirty through the scene index the plugin added for this render index. HdChangeTracker ignores
/// prims that come from a scene index. Returns false if there is none: the prims come from a scene delegate.
/// Must not be called while the render index is syncing.
bool MoonrayMarkPrimsDirty(const HdRenderIndex& renderIndex,
                           const HdSceneIndexObserver::DirtiedPrimEntries& entries);

PXR_NAMESPACE_CLOSE_SCOPE
