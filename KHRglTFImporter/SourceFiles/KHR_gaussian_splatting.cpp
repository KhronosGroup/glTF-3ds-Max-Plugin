/*
 * SPDX-License-Identifier: Apache-2.0
 * Import KHR_gaussian_splatting as a file-backed native GaussianSplat.
 */
#include "KHRglTFImporter.h"
#include <array>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <bcrypt.h>
#include <units.h>
#include <shlobj.h>
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#include <cmath>
#include <limits>
#include <stdexcept>
#include <json/json.h>

namespace {
constexpr char kExtension[] = "KHR_gaussian_splatting";
void Require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

const char *Extension(const cgltf_primitive &primitive) {
    for (size_t i = 0; i < primitive.extensions_count; ++i)
        if (strcmp(primitive.extensions[i].name, kExtension) == 0)
            return primitive.extensions[i].data;
    return nullptr;
}

// The native object first shipped with Max 2027.3. A 2027 build still
// checks for the class at runtime so it works with earlier 2027 updates.
#if MAX_RELEASE >= 29000
const Class_ID kGaussianSplat(1805920376u, 1403524741u);
constexpr size_t kChunk = 4096;

const cgltf_accessor *Attribute(const cgltf_primitive &p, const std::string &name) {
    for (size_t i = 0; i < p.attributes_count; ++i)
        if (p.attributes[i].name == name)
            return p.attributes[i].data;
    return nullptr;
}

template <class T> T ReadNumber(const uint8_t *p) {
    T value;
    memcpy(&value, p, sizeof(value));
    return value;
}

size_t Bytes(cgltf_component_type type) {
    switch (type) {
    case cgltf_component_type_r_8:
    case cgltf_component_type_r_8u:
        return 1;
    case cgltf_component_type_r_16:
    case cgltf_component_type_r_16u:
        return 2;
    case cgltf_component_type_r_32u:
    case cgltf_component_type_r_32f:
        return 4;
    default:
        throw std::runtime_error("Invalid splat component type.");
    }
}

const uint8_t *CheckedRange(const cgltf_buffer_view *view, size_t offset, size_t stride, size_t width,
                            size_t count) {
    Require(view && view->buffer && view->buffer->data && !view->has_meshopt_compression,
            "Missing or compressed splat buffer.");
    Require(view->offset <= view->buffer->size && view->size <= view->buffer->size - view->offset &&
                offset <= view->size && width <= view->size - offset && stride >= width && count &&
                count - 1 <= (view->size - offset - width) / stride,
            "Splat buffer range is invalid.");
    return static_cast<const uint8_t *>(view->buffer->data) + view->offset + offset;
}

unsigned Index(const uint8_t *p, cgltf_component_type type) {
    switch (type) {
    case cgltf_component_type_r_8u:
        return *p;
    case cgltf_component_type_r_16u:
        return ReadNumber<uint16_t>(p);
    case cgltf_component_type_r_32u:
        return ReadNumber<uint32_t>(p);
    default:
        throw std::runtime_error("Invalid point index type.");
    }
}

float Component(const uint8_t *p, cgltf_component_type type, bool normalized) {
    switch (type) {
    case cgltf_component_type_r_32f:
        return ReadNumber<float>(p);
    case cgltf_component_type_r_8: {
        float n = ReadNumber<int8_t>(p);
        return normalized ? std::max(-1.0f, n / 127.0f) : n;
    }
    case cgltf_component_type_r_16: {
        float n = ReadNumber<int16_t>(p);
        return normalized ? std::max(-1.0f, n / 32767.0f) : n;
    }
    case cgltf_component_type_r_8u:
        return normalized ? *p / 255.0f : *p;
    case cgltf_component_type_r_16u: {
        float n = ReadNumber<uint16_t>(p);
        return normalized ? n / 65535.0f : n;
    }
    default:
        throw std::runtime_error("Invalid splat attribute component.");
    }
}

// Validate all offsets before reading. Sparse values are tightly packed even
// when the base accessor is interleaved.
template <class F> void ReadAccessor(const cgltf_accessor &a, size_t dims, F write) {
    Require(a.count && a.count <= INT_MAX, "Unsupported splat accessor length.");
    size_t width = dims * Bytes(a.component_type);
    if (a.buffer_view) {
        size_t stride = a.stride ? a.stride : width;
        auto p = CheckedRange(a.buffer_view, a.offset, stride, width, a.count);
        for (size_t i = 0; i < a.count; ++i)
            write(i, p + i * stride);
    }
    if (a.is_sparse) {
        auto &s = a.sparse;
        Require(s.count && s.count <= a.count, "Invalid sparse point count.");
        size_t step = Bytes(s.indices_component_type);
        auto indices = CheckedRange(s.indices_buffer_view, s.indices_byte_offset, step, step, s.count);
        auto values = CheckedRange(s.values_buffer_view, s.values_byte_offset, width, width, s.count);
        unsigned prev = 0;
        for (size_t i = 0; i < s.count; ++i) {
            unsigned ix = Index(indices + i * step, s.indices_component_type);
            Require(ix < a.count && (!i || ix > prev), "Invalid sparse point index.");
            write(ix, values + i * width);
            prev = ix;
        }
    }
}

enum class Kind {
    Position,
    Rotation,
    Scale,
    Opacity,
    SH
};

std::vector<float> Values(const cgltf_accessor *a, size_t count, Kind kind) {
    size_t dims = kind == Kind::Rotation ? 4 : kind == Kind::Opacity ? 1 : 3;
    cgltf_type shape = dims == 4 ? cgltf_type_vec4 : dims == 3 ? cgltf_type_vec3 : cgltf_type_scalar;
    Require(a && a->type == shape && a->count == count, "Missing or mismatched splat accessor.");
    auto t = a->component_type;
    bool f = t == cgltf_component_type_r_32f && !a->normalized;
    bool u = t == cgltf_component_type_r_8u || t == cgltf_component_type_r_16u;
    bool s = t == cgltf_component_type_r_8 || t == cgltf_component_type_r_16;
    Require(f || (kind == Kind::Position && (u || s)) || (kind == Kind::Scale && u) ||
                (kind == Kind::Opacity && u && a->normalized) ||
                (kind == Kind::Rotation && s && a->normalized),
            "Unsupported splat accessor representation.");
    std::vector<float> out(count * dims);
    size_t step = Bytes(t);
    ReadAccessor(*a, dims, [&](size_t row, const uint8_t *src) {
        for (size_t k = 0; k < dims; ++k) {
            float n = Component(src + k * step, t, a->normalized);
            Require(std::isfinite(n), "Non-finite splat attribute.");
            out[row * dims + k] = n;
        }
    });
    return out;
}

struct SplatData {
    size_t count;
    bool linear;
    std::vector<unsigned> indices;
    std::vector<float> position, rotation, scale, opacity;
    std::vector<std::vector<float>> sh;
};

SplatData Decode(const cgltf_primitive &p, const char *json) {
    Require(p.type == cgltf_primitive_type_points && !p.has_draco_mesh_compression,
            "Expected an uncompressed POINTS splat primitive.");
    Json::Value meta;
    Json::CharReaderBuilder builder;
    std::string errors;
    std::unique_ptr<Json::CharReader> parser(builder.newCharReader());
    Require(parser->parse(json, json + strlen(json), &meta, &errors) && meta.isObject() &&
                meta["kernel"] == "ellipse" &&
                (meta["colorSpace"] == "srgb_rec709_display" || meta["colorSpace"] == "lin_rec709_display") &&
                meta.get("projection", "perspective") == "perspective" &&
                meta.get("sortingMethod", "cameraDistance") == "cameraDistance",
            "Unsupported Gaussian kernel, color space, projection or sorting method.");
    auto pos = Attribute(p, "POSITION");
    Require(pos && pos->count && pos->count <= INT_MAX, "Invalid splat POSITION accessor.");
    SplatData d;
    d.count = pos->count;
    d.linear = meta["colorSpace"] == "lin_rec709_display";
    std::string prefix = std::string(kExtension) + ":";
    d.position = Values(pos, d.count, Kind::Position);
    d.rotation = Values(Attribute(p, prefix + "ROTATION"), d.count, Kind::Rotation);
    d.scale = Values(Attribute(p, prefix + "SCALE"), d.count, Kind::Scale);
    d.opacity = Values(Attribute(p, prefix + "OPACITY"), d.count, Kind::Opacity);
    for (int l = 0; l <= 3; ++l) {
        size_t before = d.sh.size();
        for (int m = 0; m < 2 * l + 1; ++m) {
            auto a = Attribute(p, prefix + "SH_DEGREE_" + std::to_string(l) + "_COEF_" + std::to_string(m));
            if (a)
                d.sh.push_back(Values(a, d.count, Kind::SH));
        }
        Require(d.sh.size() == static_cast<size_t>((l + 1) * (l + 1)) || (l && d.sh.size() == before),
                "Incomplete spherical-harmonic bands.");
    }
    if (p.indices) {
        auto &a = *p.indices;
        Require((a.component_type == cgltf_component_type_r_8u ||
                 a.component_type == cgltf_component_type_r_16u ||
                 a.component_type == cgltf_component_type_r_32u) &&
                    a.type == cgltf_type_scalar && !a.normalized && a.count && a.count <= INT_MAX,
                "Invalid splat indices.");
        d.indices.resize(a.count);
        ReadAccessor(a, 1, [&](size_t i, const uint8_t *src) {
            unsigned ix = Index(src, a.component_type);
            Require(ix < d.count, "Point index exceeds attribute count.");
            d.indices[i] = ix;
        });
    }
    return d;
}

// The native object reloads its PLY on scene open. A unique staging file and
// atomic content-addressed publish keep other imports and existing scenes intact.
struct PendingFile {
    std::filesystem::path path;
    ~PendingFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

std::wstring FileHash(const std::filesystem::path &path) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    struct Handles {
        BCRYPT_ALG_HANDLE &alg;
        BCRYPT_HASH_HANDLE &hash;
        ~Handles() {
            if (hash)
                BCryptDestroyHash(hash);
            if (alg)
                BCryptCloseAlgorithmProvider(alg, 0);
        }
    } handles{alg, hash};
    Require(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
                BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0,
            "Cannot initialize asset hash.");
    std::ifstream input(path, std::ios::binary);
    Require(bool(input), "Cannot read the splat asset to verify its hash.");
    std::vector<unsigned char> block(1024 * 1024);
    while (input.read(reinterpret_cast<char *>(block.data()), block.size()) || input.gcount())
        Require(BCryptHashData(hash, block.data(), static_cast<ULONG>(input.gcount()), 0) >= 0,
                "Cannot hash splat asset.");
    Require(input.eof(), "Cannot read splat asset.");
    std::array<unsigned char, 32> digest{};
    Require(BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) >= 0,
            "Cannot finish asset hash.");
    std::wostringstream name;
    for (auto value : digest)
        name << std::hex << std::setfill(L'0') << std::setw(2) << int(value);
    return name.str();
}

std::filesystem::path CachePly(const SplatData &d, float distanceScale, const std::filesystem::path &source) {
    GUID guid;
    wchar_t tempName[40]{};
    Require(SUCCEEDED(CoCreateGuid(&guid)) && StringFromGUID2(guid, tempName, 40),
            "Cannot create splat cache name.");
    PendingFile staged;
    std::ofstream output;
    auto openIn = [&](const std::filesystem::path &directory) {
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        if (ec)
            return false;
        staged.path = directory / (std::wstring(tempName) + L".part");
        output.clear();
        output.open(staged.path, std::ios::binary);
        return bool(output);
    };
    if (!openIn(std::filesystem::absolute(source).parent_path() / L".gltf-splats")) {
        PWSTR path = nullptr;
        Require(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path)),
                "Cannot locate a writable local splat cache.");
        std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> local(path, &CoTaskMemFree);
        Require(openIn(std::filesystem::path(local.get()) / L"Khronos" / L"glTF-3ds-Max-Plugin" / L"Splats"),
                "Cannot write splat cache beside the glTF file or in Local AppData.");
    }
    const float logDistanceScale = std::log(distanceScale);
    const size_t total = d.indices.empty() ? d.count : d.indices.size();
    const size_t rest = d.sh.size() - 1;
    output << "ply\nformat binary_little_endian 1.0\nelement vertex " << total << '\n';
    for (auto name : {"x", "y", "z", "f_dc_0", "f_dc_1", "f_dc_2"})
        output << "property float " << name << '\n';
    for (size_t i = 0; i < 3 * rest; ++i)
        output << "property float f_rest_" << i << '\n';
    for (auto name : {"opacity", "scale_0", "scale_1", "scale_2", "rot_0", "rot_1", "rot_2", "rot_3"})
        output << "property float " << name << '\n';
    output << "end_header\n";
    const size_t stride = 14 + 3 * rest;
    std::vector<float> block(kChunk * stride);
    for (size_t start = 0; start < total; start += kChunk) {
        size_t count = std::min(kChunk, total - start);
        float *out = block.data();
        for (size_t j = 0; j < count; ++j) {
            size_t row = d.indices.empty() ? start + j : d.indices[start + j];
            for (int axis = 0; axis < 3; ++axis)
                *out++ = d.position[row * 3 + axis] * distanceScale;
            out = std::copy_n(&d.sh[0][row * 3], 3, out);
            for (size_t rgb = 0; rgb < 3; ++rgb)
                for (size_t coeff = 0; coeff < rest; ++coeff)
                    *out++ = d.sh[1 + coeff][row * 3 + rgb];
            const float opacity = d.opacity[row];
            Require(opacity >= 0 && opacity <= 1, "Invalid Gaussian opacity.");
            // Finite extremes round to exact 0 and 1 in the native sigmoid.
            *out++ = opacity == 0 ? -110.f : opacity == 1 ? 110.f : std::log(opacity) - std::log1p(-opacity);
            for (size_t axis = 0; axis < 3; ++axis) {
                float scale = d.scale[row * 3 + axis];
                Require(scale >= 0, "Negative Gaussian scale.");
                *out++ = scale == 0 ? -110.f : std::log(scale) + logDistanceScale;
            }
            auto q = &d.rotation[row * 4];
            float len = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
            Require(std::abs(len - 1.f) <= .015f, "Non-unit Gaussian quaternion.");
            *out++ = q[3] / len;
            for (int axis = 0; axis < 3; ++axis)
                *out++ = q[axis] / len;
        }
        output.write(reinterpret_cast<const char *>(block.data()), count * stride * sizeof(float));
        Require(bool(output), "Cannot write Gaussian splat cache (check disk space).");
    }
    output.close();
    Require(bool(output), "Cannot finish writing the Gaussian splat asset.");
    auto digest = FileHash(staged.path);
    auto target = staged.path.parent_path() / (digest + L".ply");
    if (!MoveFileExW(staged.path.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH)) {
        auto e = GetLastError();
        Require((e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) && FileHash(target) == digest,
                "Cannot publish or verify the cached Gaussian splat asset.");
    }
    return target;
}

bool BuildSplat(const cgltf_primitive &prim, const char *extension, float factor,
                const std::filesystem::path &source, SingleRefMaker &keep) {
    Object *splat =
        static_cast<Object *>(GetCOREInterface()->CreateInstance(GEOMOBJECT_CLASS_ID, kGaussianSplat));
    if (!splat)
        return false;
    keep.SetRef(splat);
    IParamBlock2 *loader = nullptr;
    IParamBlock2 *display = nullptr;
    for (int i = 0; i < splat->NumParamBlocks(); ++i) {
        auto pb = splat->GetParamBlock(i);
        if (!pb)
            continue;
        if (!_wcsicmp(pb->GetDesc()->int_name, L"GaussianSplatObjectParams"))
            loader = pb;
        if (pb->GetDesc()->NameToIndex(L"splatsRGBSpace") >= 0)
            display = pb;
    }
    if (!loader || loader->GetDesc()->NameToIndex(L"sourceFile") < 0 || !display)
        return false;
    auto d = Decode(prim, extension);
    Require(display->SetValueByName(L"splatsRGBSpace", d.linear ? 3 : 1, 0) &&
                display->SetValueByName(L"splatDisplayType", 0, 0) &&
                display->SetValueByName(L"displayPoints", FALSE, 0) &&
                display->SetValueByName(L"instanceDisplay", FALSE, 0),
            "Cannot configure native GaussianSplat display settings.");
    // Express PLY rows in the already-configured glTF import scale, in the
    // current system-unit type. Unit magnitude must also be honored.
    int unitType = 0;
    float systemUnit = 1.f;
    GetSystemUnitInfo(&unitType, &systemUnit);
    float distanceScale = factor * systemUnit;
    Require(distanceScale > 0 && std::isfinite(distanceScale), "Invalid glTF import scale.");
    auto path = CachePly(d, distanceScale, source);
    Require(loader->SetValueByName(L"preset", 1, 0) && loader->SetValueByName(L"upAxis", 2, 0) &&
                loader->SetValueByName(L"units", unitType, 0) &&
                loader->SetValueByName(L"sourceFile", path.c_str(), 0),
            "Cannot configure native GaussianSplat loading.");
    return true;
}
#endif
} // namespace

bool glTFImporter_Core::PrepareGaussianSplats(std::string &error) {
    try {
        for (size_t m = 0; m < m_glTF_data->meshes_count; ++m) {
            const auto &mesh = m_glTF_data->meshes[m];
            for (size_t i = 0; i < mesh.primitives_count; ++i) {
                auto *prim = &mesh.primitives[i];
                const char *ext = Extension(*prim);
                if (!ext)
                    continue;
#if MAX_RELEASE >= 29000
                auto ref = std::make_shared<SingleRefMaker>();
                if (BuildSplat(*prim, ext, m_scale, m_fullpath, *ref)) {
                    m_GaussianSplats.emplace(prim, std::move(ref));
                    continue;
                }
#endif
                for (size_t k = 0; k < m_glTF_data->extensions_required_count; ++k)
                    Require(strcmp(kExtension, m_glTF_data->extensions_required[k]) != 0,
                            "This file requires Gaussian splat support in 3ds Max 2027.3 or newer.");
            }
        }
        return true;
    } catch (const std::exception &e) {
        error = e.what();
        return false;
    }
}

void glTFImporter_Core::AttachGaussianSplats(cgltf_mesh *mesh, INode *root, cgltf_primitive *primary) {
    for (size_t i = 0; i < mesh->primitives_count; ++i) {
        auto prim = &mesh->primitives[i];
        auto it = m_GaussianSplats.find(prim);
        if (it == m_GaussianSplats.end() || prim == primary)
            continue;
        auto object = static_cast<Object *>(it->second->GetRef());
        if (!m_Instancing)
            object = static_cast<Object *>(CloneRefHierarchy(object));
        INode *child = GetCOREInterface()->CreateObjectNode(object);
        TSTR name;
        name.printf(_T("%s_Splat_%zu"), root->GetName(), i + 1);
        child->SetName(name);
        root->AttachChild(child, FALSE);
    }
}
