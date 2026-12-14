// Copyright 2023-2026 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
#include <pxr/base/tf/stringUtils.h>
#include "shader_utils.h"
#include "renderDelegate.h"
#include "ValueConverter.h"
#include "light.h"
#include "shader_utils.h"

#include <pxr/imaging/hd/material.h>

// turn this on to use a proxy SwitchMaterial for terminals, 
// so that assignments remain valid even if the material network is modified
// #define USE_PROXY_TERMINAL 1

using namespace pxr;
using namespace hdMoonray;
namespace {

const std::string rdlClassSwitchMaterial("SwitchMaterial");
const std::string rdlAttrSwitchChoice("choice");
const std::string rdlAttrSwitchMaterial0("material0");

// get an object attribute from a parameter value,
// depending on the interface type of the attribute.
// There is no way to directly specify an object parameter value in UsdShade,
// so we have to use a string path and look up the object.
MoonrayObject
getObjectAttributeValue(
    const MoonrayAttribute& attribute,
    const VtValue& val, 
    HdMoonray_RenderDelegate& renderDelegate,
    HdSceneDelegate *sceneDelegate)
{
    // LightSet RDL attributes are set from a list of light paths in USD.
    if (attribute.hasInterfaceType(hdMoonray::MoonrayAttribute::InterfaceType::INTERFACE_LIGHTSET) &&
        val.IsHolding<VtStringArray>()) {
            std::set<MoonrayObject> lights;
            VtStringArray strings = val.UncheckedGet<VtStringArray>();
            for (std::string s : strings) {
                SdfPath lightPath(s);
                hdMoonray::MoonrayObject rdlLight = hdMoonray::HdMoonray_Light::lightForMaterialLink(sceneDelegate, lightPath);
                if (rdlLight.isValid()) {
                    lights.insert(rdlLight);
                }
            }
            return renderDelegate.scene().getLightSet(lights);
    }
    return MoonrayObject();
}

// lookup for node connections
// attrname -> path of the connected node
using Connections = std::unordered_map<std::string, SdfPath>;

// Houdini authors a ramp's interpolation as basis tokens ("hermite", "linear", ...) on the
// "<ramp>_interpolations" input: one token per knot (MoonRay's Houdini shader translator), or a
// single token for the whole ramp (Houdini's default translator). Moonray ramps take one
// interpolation per knot (IntVector, same length as "<ramp>_positions").
bool
isRampInterpolations(const std::string& attrName)
{
    static const std::string suffix("interpolations");
    return attrName.size() >= suffix.size() &&
           attrName.compare(attrName.size() - suffix.size(), suffix.size(), suffix) == 0;
}

int
rampInterpolation(const std::string& basis)
{
    // Moonray: None 0 | Linear 1 | Exponential Up 2 | Exponential Down 3 | Smooth 4 |
    //          Catmull Rom 5 | Monotone Cubic 6
    if (basis == "constant") return 0;
    if (basis == "linear") return 1;
    if (basis == "catmull-rom" || basis == "catmullrom") return 5;
    if (basis == "monotonecubic") return 6;
    return 4; // hermite, bezier, bspline -> smooth
}

VtIntArray
rampInterpolations(const VtTokenArray& bases)
{
    VtIntArray interps(bases.size());
    for (size_t i = 0; i < bases.size(); ++i) {
        interps[i] = rampInterpolation(bases[i].GetString());
    }
    return interps;
}

VtIntArray
rampInterpolations(const TfToken& basis, const std::map<TfToken, VtValue>& parameters,
                   const std::string& attrName)
{
    const int interp = rampInterpolation(basis.GetString());

    std::string positionsName = attrName.substr(0, attrName.size() - std::string("interpolations").size()) +
                                "positions";
    size_t knots = 0;
    auto pos = parameters.find(TfToken(positionsName));
    if (pos != parameters.end()) {
        if (pos->second.IsHolding<VtFloatArray>()) knots = pos->second.UncheckedGet<VtFloatArray>().size();
        else if (pos->second.IsHolding<VtDoubleArray>()) knots = pos->second.UncheckedGet<VtDoubleArray>().size();
    }
    return VtIntArray(knots, interp);
}

// construct a Moonray shader SceneObject from a HdMaterialNode, and set its parameters
MoonrayObject
makeMoonrayShader(
    HdMoonray_RenderDelegate& renderDelegate,
    HdSceneDelegate *sceneDelegate,
    const HdMaterialNode& node,
    const Connections& connections,
    const SdfPath& nodeId) 
{
    MoonrayObject shaderObj = renderDelegate.scene().create(node.identifier.GetString(), nodeId);
    if (shaderObj.isValid()) {
        try {
            UpdateGuard guard(shaderObj); 
            for (auto attrIt = shaderObj.beginAttributes(); attrIt != shaderObj.endAttributes(); ++attrIt) {
                const std::string& attrName = (*attrIt).name();
                // check first for a connection
                auto connIt = connections.find(attrName);
                if (connIt != connections.end()) {
                    MoonrayObject input = renderDelegate.scene().getObject(connIt->second);
                    (*attrIt).set(input);
                    continue;
                }

                // if no connection, look for a direct value in the node parameters
                (*attrIt).bind(MoonrayObject());

                auto valIt = node.parameters.find(TfToken(attrName));
                if (valIt != node.parameters.end()) {
                    // Object valued RDL attributes are handled specially.
                    if ((*attrIt).type() == MoonrayAttribute::Type::TYPE_SCENE_OBJECT) {
                        MoonrayObject obj = getObjectAttributeValue(*attrIt, valIt->second, renderDelegate, sceneDelegate);
                        (*attrIt).set(obj);
                    } else if (valIt->second.IsHolding<TfToken>() && isRampInterpolations(attrName)) {
                        const VtIntArray interps = rampInterpolations(valIt->second.UncheckedGet<TfToken>(),
                                                                      node.parameters, attrName);
                        if (interps.empty()) {
                            (*attrIt).setToDefault(); // positions not authored: keep the default ramp
                        } else {
                            (*attrIt).set(VtValue(interps));
                        }
                    } else if (valIt->second.IsHolding<VtTokenArray>() && isRampInterpolations(attrName)) {
                        (*attrIt).set(VtValue(rampInterpolations(valIt->second.UncheckedGet<VtTokenArray>())));
                    } else {
                        (*attrIt).set(valIt->second);
                    }
                } else {
                    (*attrIt).setToDefault();
                }
            }
        } catch (const std::exception& e) {
            Logger::error(node.path, ": ", e.what());
            return MoonrayObject();
        }
    }
    return shaderObj;
}

// helper for getTerminalInternal
std::string
getNodeWithChannelName(const std::string& nodePath,
                       const std::string& channelName)
{
    return nodePath + std::string(".") + channelName;
}

}

namespace {

// ---------------------------------------------------------------------------------------------
// MaterialX ("mtlx" render context) -> Moonray network rewrite.
// Moonray has no MaterialX surface shader; materialx_shaders provides the MaterialX pattern nodes
// (ND_* under their MaterialX names, passed through unchanged). Translated here:
//   ND_standard_surface_surfaceshader -> DwaBaseMaterial (parameters renamed, lobes switched on)
//   ND_image_*                        -> ImageMap (sRGB 'auto' for colour, raw for data)
//   ND_normalmap*  (in <- ND_image_*) -> ImageNormalMap reading that image's file
//   ND_displacement_float             -> NormalDisplacement
// Parameter renames apply to both values and incoming connections.
// ---------------------------------------------------------------------------------------------
using ParamMap = std::map<TfToken, VtValue>;

const std::map<std::string, std::string>&
standardSurfaceToDwaBase()
{
    static const std::map<std::string, std::string> m = {
        {"base_color", "albedo"},           {"metalness", "metallic"},
        {"specular_roughness", "roughness"}, {"specular", "specular"},
        {"specular_IOR", "refractive_index"}, {"coat", "clearcoat"},
        {"coat_roughness", "clearcoat_roughness"}, {"coat_IOR", "clearcoat_refractive_index"},
        {"transmission", "transmission"},   {"transmission_color", "transmission_color"},
        {"emission_color", "emission"},     {"normal", "input_normal"}};
    return m;
}

bool
isImageNode(const TfToken& id)
{
    return TfStringStartsWith(id.GetString(), "ND_image_");
}

float
floatParam(const ParamMap& params, const char* name, float fallback)
{
    auto it = params.find(TfToken(name));
    if (it == params.end()) return fallback;
    if (it->second.IsHolding<float>()) return it->second.UncheckedGet<float>();
    if (it->second.IsHolding<double>()) return float(it->second.UncheckedGet<double>());
    return fallback;
}

bool
isConnected(const HdMaterialNetwork& net, const SdfPath& node, const char* input)
{
    for (const HdMaterialRelationship& rel : net.relationships) {
        if (rel.outputId == node && rel.outputName == input) return true;
    }
    return false;
}

HdMaterialNetwork
translateMtlxNetwork(const HdMaterialNetwork& in)
{
    bool hasMtlx = false;
    for (const HdMaterialNode& n : in.nodes) {
        if (TfStringStartsWith(n.identifier.GetString(), "ND_")) { hasMtlx = true; break; }
    }
    if (!hasMtlx) return in;

    HdMaterialNetwork out;
    out.primvars = in.primvars;
    std::map<SdfPath, const std::map<std::string, std::string>*> renames; // translated surface nodes
    std::set<std::pair<SdfPath, TfToken>> dropped;                     // connections to remove

    for (const HdMaterialNode& n : in.nodes) {
        HdMaterialNode t = n;
        const std::string& id = n.identifier.GetString();
        if (id == "ND_standard_surface_surfaceshader") {
            t.identifier = TfToken("DwaBaseMaterial");
            t.parameters.clear();
            const auto& m = standardSurfaceToDwaBase();
            for (const auto& p : n.parameters) {
                auto r = m.find(p.first.GetString());
                if (r != m.end()) t.parameters[TfToken(r->second)] = p.second;
            }
            // base weight: fold into a constant base colour (a connected colour assumes base = 1)
            const float base = floatParam(n.parameters, "base", 1.0f);
            auto bc = n.parameters.find(TfToken("base_color"));
            if (base != 1.0f && bc != n.parameters.end() && bc->second.IsHolding<GfVec3f>()) {
                t.parameters[TfToken("albedo")] = VtValue(bc->second.UncheckedGet<GfVec3f>() * base);
            }
            // lobes that DwaBaseMaterial keeps off unless asked
            const float emission = floatParam(n.parameters, "emission", 0.0f);
            const bool emissive = emission > 0.0f || isConnected(in, n.path, "emission");
            t.parameters[TfToken("show_emission")] = VtValue(emissive);
            auto ec = n.parameters.find(TfToken("emission_color"));
            if (emissive && emission != 1.0f && ec != n.parameters.end() && ec->second.IsHolding<GfVec3f>()) {
                t.parameters[TfToken("emission")] = VtValue(ec->second.UncheckedGet<GfVec3f>() * emission);
            }
            const float coat = floatParam(n.parameters, "coat", 0.0f);
            t.parameters[TfToken("show_clearcoat")] = VtValue(coat > 0.0f || isConnected(in, n.path, "coat"));
            auto op = n.parameters.find(TfToken("opacity"));
            if (op != n.parameters.end() && op->second.IsHolding<GfVec3f>()) {
                const GfVec3f o = op->second.UncheckedGet<GfVec3f>();
                t.parameters[TfToken("presence")] = VtValue((o[0] + o[1] + o[2]) / 3.0f);
            }
            renames[n.path] = &m;
        } else if (isImageNode(n.identifier)) {
            t.identifier = TfToken("ImageMap");
            t.parameters.clear();
            auto f = n.parameters.find(TfToken("file"));
            if (f != n.parameters.end()) t.parameters[TfToken("texture")] = f->second;
            const bool colour = TfStringEndsWith(id, "_color3") || TfStringEndsWith(id, "_color4");
            t.parameters[TfToken("gamma")] = VtValue(colour ? 2 : 0); // auto (sRGB 8-bit) : off
        } else if (TfStringStartsWith(id, "ND_normalmap")) {
            t.identifier = TfToken("ImageNormalMap");
            t.parameters.clear();
            for (const HdMaterialRelationship& rel : in.relationships) {
                if (rel.outputId != n.path || rel.outputName != "in") continue;
                for (const HdMaterialNode& src : in.nodes) {
                    if (src.path != rel.inputId || !isImageNode(src.identifier)) continue;
                    auto f = src.parameters.find(TfToken("file"));
                    if (f != src.parameters.end()) {
                        t.parameters[TfToken("tangent_space_normal_texture")] = f->second;
                    }
                }
                dropped.insert({n.path, rel.outputName});
            }
        } else if (id == "ND_displacement_float") {
            t.identifier = TfToken("NormalDisplacement");
            t.parameters.clear();
            auto d = n.parameters.find(TfToken("displacement"));
            if (d != n.parameters.end()) t.parameters[TfToken("height")] = d->second;
            t.parameters[TfToken("height_multiplier")] = VtValue(floatParam(n.parameters, "scale", 1.0f));
            t.parameters[TfToken("zero_value")] = VtValue(0.0f);
            static const std::map<std::string, std::string> dispMap = {{"displacement", "height"}};
            renames[n.path] = &dispMap;
        }
        out.nodes.push_back(t);
    }

    for (const HdMaterialRelationship& rel : in.relationships) {
        if (dropped.count({rel.outputId, rel.outputName})) continue;
        HdMaterialRelationship r = rel;
        auto it = renames.find(rel.outputId);
        if (it != renames.end()) {
            auto m = it->second->find(rel.outputName.GetString());
            if (m == it->second->end()) continue; // input with no Moonray equivalent
            r.outputName = TfToken(m->second);
        }
        out.relationships.push_back(r);
    }
    return out;
}

} // namespace

namespace hdMoonray {

    void dumpMaterialNetworkMap(const HdMaterialNetworkMap& networkmap);

MoonrayObject
getTerminalInternal(const SdfPath& id, 
            const std::string& terminalName, 
            HdMoonray_RenderDelegate& renderDelegate, 
            HdSceneDelegate* sceneDelegate)
{
    VtValue resource = sceneDelegate->GetMaterialResource(id);
    if (!resource.IsHolding<HdMaterialNetworkMap>()) {
        return MoonrayObject();
    }
    const HdMaterialNetworkMap& networkmap = resource.UncheckedGet<HdMaterialNetworkMap>();
    // HDMOONRAY_DUMP_MATERIALS=1 prints every material network hdMoonray receives (lookdev debugging)
    static const bool dumpMaterials = std::getenv("HDMOONRAY_DUMP_MATERIALS") != nullptr;
    if (dumpMaterials) {
        std::cout << "hdMoonray material " << id << " terminal '" << terminalName << "'" << std::endl;
        dumpMaterialNetworkMap(networkmap);
    }
    auto iter = networkmap.map.find(TfToken(terminalName));
    if (iter == networkmap.map.end()) {
        return MoonrayObject();
    }

    const HdMaterialNetwork network = translateMtlxNetwork(iter->second);

    // collect the connections for lookup by output node and output attribute name
    // (HDM-424 : we want to avoid marking the bindings dirty by clearing and re-setting them)
    TfHashMap<SdfPath, Connections, SdfPath::Hash> connections;
    for (const HdMaterialRelationship& rel : network.relationships) {
        Connections& conn = connections[rel.outputId.MakeAbsolutePath(id)];
        conn[rel.outputName.GetString()] = rel.inputId.MakeAbsolutePath(id);
    }

    MoonrayObject last;
    for (const HdMaterialNode& node : network.nodes) {
        MoonrayObject next;

        // Moonray name must be absolute so that it is unique in the scene.
        // (HDM-401 : USD 0.25.5 returns relative node paths)
        SdfPath absPath = node.path.MakeAbsolutePath(id);
        next = makeMoonrayShader(renderDelegate,
                                 sceneDelegate,
                                 node,
                                 connections[absPath],
                                 absPath);
        if (dumpMaterials) {
            std::cout << "  created " << node.identifier << " " << absPath
                      << (next.isValid() ? " ok" : " FAILED") << std::endl;
        }
        if (next.isValid()) last = next; // HDM-368 : don't give up on error
    }

    return last.isValid() ? last : MoonrayObject();
}

MoonrayObject
getTerminal(const SdfPath& id,
            const std::string& terminalName,
            HdMoonray_RenderDelegate& renderDelegate,
            HdSceneDelegate* sceneDelegate)
{
    MoonrayObject terminal = getTerminalInternal(id, terminalName, renderDelegate, sceneDelegate);
#if defined(USE_PROXY_TERMINAL)
    // where possible, we return a "proxy" object that has the same effect as the actual terminal,
    // but is named independently of the material network content. Assignments of the proxy will remain valid
    // even if the material network is modified in a way that changes the rdl2 name of the terminal.
    if (terminal.isValid() && terminal.hasInterfaceType(MoonrayAttribute::InterfaceType::INTERFACE_MATERIAL)) {
        MoonrayObject proxy = renderDelegate.scene().createObject(rdlClassSwitchMaterial, id, "_" + terminalName);
        if (proxy.isValid()) {
            UpdateGuard guard(proxy);
            proxy.set(rdlAttrSwitchChoice, 0);
            proxy.set(rdlAttrSwitchMaterial0, terminal);
            return proxy;
        }
    }
#endif
    return terminal;
}

MoonrayObject
getNodeByConnection(const SdfPath& id, 
                    const std::string& paramName,
                    HdMoonray_RenderDelegate& renderDelegate, 
                    HdSceneDelegate* sceneDelegate)
{
    MoonrayObject ret = MoonrayObject();
    VtValue hdMatVal = sceneDelegate->GetMaterialResource(id);
    if (!hdMatVal.IsHolding<HdMaterialNetworkMap>()) {
        return ret;
    }
    const HdMaterialNetworkMap& networkmap = hdMatVal.UncheckedGet<HdMaterialNetworkMap>();
    SdfPath inputId;
    for (auto const& iter : networkmap.map) {
        const HdMaterialNetwork network = translateMtlxNetwork(iter.second);
        for (const HdMaterialRelationship& rel : network.relationships) {
            if (rel.outputName == paramName){
                inputId = rel.inputId;
                break;
            }
        }
        if (inputId.IsEmpty())
            continue;

        // found the connected network, import all the shader nodes
        // and set the connected one
        Connections connections;
        for (const HdMaterialNode & node : network.nodes) {
            // we have to skip the actual light filter node
            if (node.identifier == "MoonrayLightFilter" || 
                node.path == id) {
                continue;
            }
            const std::string nodeName = node.path.GetString();
            MoonrayObject shader = makeMoonrayShader(renderDelegate, 
                                                     sceneDelegate, 
                                                     node, 
                                                     connections,
                                                     node.path.MakeAbsolutePath(id));
            if (shader.isNull()) continue;
            if (node.path == inputId) ret = shader;
        }
    }
    return ret;
}

void
dumpMaterialNetworkMap(const HdMaterialNetworkMap& networkmap)
{
    std::cout << "=== Material Networks ===" << std::endl;
    for (auto const& iter : networkmap.map) {
        const TfToken & terminalName = iter.first;
        const HdMaterialNetwork & network = iter.second;

        std::cout << "Terminal '" << terminalName << "':" << std::endl;

        std::cout << "  primvars:";
        for (const TfToken& primvarName : network.primvars) {
            std::cout << " " << primvarName;
        }
        std::cout << std::endl;

        unsigned i = 0;
        for (const HdMaterialNode & node : network.nodes) {
            std::cout << "  node " << i++ << ": " << node.identifier << " " << node.path << std::endl;
            for (auto const& jter : node.parameters) {
                std::cout << "    " << jter.first << " = " << jter.second
                          << " [" << jter.second.GetTypeName() << "] " << std::endl;
            }
        }

        for (const HdMaterialRelationship& rel : network.relationships) {
            std::cout << "  " << rel.outputId << "." << rel.outputName
                      << " bound to "<< rel.inputId << "." << rel.inputName
                      <<  std::endl;
        }
        std::cout << "---" << std::endl;
    }

    std::cout << "=========================" << std::endl;
}


} // namespace hdMoonray