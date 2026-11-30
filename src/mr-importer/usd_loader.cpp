/**
 * \file usd_loader.cpp
 * \brief USD import into runtime asset structures via LightUSD's native API.
 *
 * The stage is loaded through LightUSD's native next API.
 * World matrices stay in USD's row-vector convention: a child's world matrix is
 * local * parent, unless the prim resets the transform stack, in which case the
 * parent is the stage up-axis correction. A Z-up stage maps +Z to +Y on that
 * matrix. The stored Transform is the transpose so column-vector consumers see
 * the same mapping. Vertex positions are not rewritten.
 *
 * Material conversion writes one pre-sized slot from TBB. Mesh arrays are read
 * on the calling thread: native instances share one prim spec, and LightUSD
 * materializes a lazy crate array in place, so those reads are not safe from
 * worker threads and must not be repeated once per instance. Triangulation of
 * the copied arrays still runs in parallel. Further visits of the same spec,
 * material, and guide flag append another world matrix to that mesh. A mesh is
 * split after 10 transforms: mr-graphics sizes its per-mesh visible-instance
 * buffer to max_instance_number_per_object, which defaults to 10, and a longer
 * list makes the culling shader write off the end of that buffer.
 */

#include "mr-importer/importer.hpp"

#include "flowgraph.hpp"
#include "pch.hpp"

#include "next/eval/xform-eval.hh"
#include "next/layer/asset-anchor.hh"
#include "next/layer/prim-spec.hh"
#include "next/load-usd.hh"
#include "next/schema/geom-mesh.hh"
#include "next/schema/usd-geom-camera.hh"
#include "next/schema/usd-lux.hh"
#include "next/schema/usd-shade.hh"
#include "next/types/type-id.hh"
#include "next/types/value-view.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mr {
inline namespace importer {
namespace {

using lightusd::next::Stage;
using lightusd::next::UsdPrim;
using lightusd::next::Value;
using RowMatrix = std::array<double, 16>;

RowMatrix identity_matrix()
{
  return RowMatrix{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
}

void multiply_row_major(RowMatrix const &a, RowMatrix const &b, RowMatrix &out)
{
  RowMatrix result{};
  for (int row = 0; row < 4; ++row) {
    for (int col = 0; col < 4; ++col) {
      double value = 0;
      for (int k = 0; k < 4; ++k) {
        value += a[row * 4 + k] * b[k * 4 + col];
      }
      result[row * 4 + col] = value;
    }
  }
  out = result;
}

/** Transpose a USD row-major matrix into a column-vector Transform. */
Transform transform_from_row_major(RowMatrix const &m)
{
  return Transform(static_cast<float>(m[0]),
      static_cast<float>(m[4]),
      static_cast<float>(m[8]),
      static_cast<float>(m[12]),
      static_cast<float>(m[1]),
      static_cast<float>(m[5]),
      static_cast<float>(m[9]),
      static_cast<float>(m[13]),
      static_cast<float>(m[2]),
      static_cast<float>(m[6]),
      static_cast<float>(m[10]),
      static_cast<float>(m[14]),
      static_cast<float>(m[3]),
      static_cast<float>(m[7]),
      static_cast<float>(m[11]),
      static_cast<float>(m[15]));
}

/**
 * Z-up stages map +Z onto +Y with the same rotation the previous importer
 * applied after the local-to-world matrix (row vectors, so the correction is
 * on the right). Y-up stages stay identity.
 */
RowMatrix stage_up_axis_correction(Stage const &stage)
{
  std::string up = stage.GetUpAxis();
  for (char &c : up) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  if (up == "Z") {
    return RowMatrix{1, 0, 0, 0, 0, 0, -1, 0, 0, 1, 0, 0, 0, 0, 0, 1};
  }
  return identity_matrix();
}

RowMatrix local_matrix(UsdPrim const &prim)
{
  // The schema wrapper mis-parses rotateZYX (and the other non-XYZ orders) as a
  // single-axis op and then returns identity. The evaluator applies the
  // authored Euler order. Time 0 is the default sample used by the previous loader.
  RowMatrix local = identity_matrix();
  if (!lightusd::next::ComputeLocalTransform(prim, local.data(), 0.0)) {
    return identity_matrix();
  }
  return local;
}

bool prim_is_visited(UsdPrim const &prim)
{
  return prim.IsValid() && prim.IsActive() && prim.IsDefined() && !prim.IsAbstract();
}

std::optional<float> authored_float(UsdPrim const &prim, char const *name)
{
  Value const *value = prim.GetPropertyValue(name);
  if (!value) {
    return std::nullopt;
  }
  if (float const *f = value->as_float()) {
    return *f;
  }
  if (double const *d = value->as_double()) {
    return static_cast<float>(*d);
  }
  return std::nullopt;
}

bool authored_vec3(UsdPrim const &prim, char const *name, float out[3])
{
  Value const *value = prim.GetPropertyValue(name);
  if (!value) {
    return false;
  }
  if (float const *f = value->as_float3()) {
    out[0] = f[0];
    out[1] = f[1];
    out[2] = f[2];
    return true;
  }
  if (double const *d = value->as_double3()) {
    out[0] = static_cast<float>(d[0]);
    out[1] = static_cast<float>(d[1]);
    out[2] = static_cast<float>(d[2]);
    return true;
  }
  return false;
}

std::string prim_path_from_connection(std::string path)
{
  auto const slash = path.rfind('/');
  auto const dot = path.rfind('.');
  if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
    path.resize(dot);
  }
  return path;
}

void triangulate_faces_from_counts(int const *face_vertex_counts,
    size_t nfaces,
    int const *face_vertex_indices,
    std::vector<Index> &out)
{
  out.clear();
  int idx = 0;
  for (size_t fi = 0; fi < nfaces; ++fi) {
    int const n = face_vertex_counts[fi];
    if (n < 3) {
      idx += n;
      continue;
    }
    int const base = idx;
    for (int t = 1; t < n - 1; ++t) {
      out.push_back(static_cast<Index>(face_vertex_indices[base]));
      out.push_back(static_cast<Index>(face_vertex_indices[base + t]));
      out.push_back(static_cast<Index>(face_vertex_indices[base + t + 1]));
    }
    idx += n;
  }
}

float lux_effective_intensity(float intensity, float exposure)
{
  return intensity * std::pow(2.0f, exposure);
}

bool is_guide_purpose(UsdPrim const &prim)
{
  Value const *value = prim.GetPropertyValue("purpose");
  if (!value) {
    return false;
  }
  return value->as_token() == "guide";
}

struct MeshGeometryScratch {
  std::vector<Position> positions;
  std::vector<int> face_vertex_counts;
  std::vector<int> face_vertex_indices;
  std::vector<float> normals_xyz;
  std::vector<float> uv_xy;
};

struct MeshBuildItem {
  MeshGeometryScratch scratch;
  std::vector<RowMatrix> worlds;
  std::string name;
  size_t material_index = 0;
  bool guide = false;
};

struct GeometryKey {
  void const *spec = nullptr;
  size_t material = 0;
  bool guide = false;

  bool operator==(GeometryKey const &other) const
  {
    return spec == other.spec && material == other.material && guide == other.guide;
  }
};

// mr-graphics allocates one visible-instance slot per
// max_instance_number_per_object (default 10) and indexes it with the visible
// instance number. More than that on one mesh is a GPU out-of-range write.
constexpr size_t max_transforms_per_mesh = 10;

struct GeometryKeyHash {
  size_t operator()(GeometryKey const &key) const
  {
    size_t hash = std::hash<void const *>{}(key.spec);
    hash ^= std::hash<size_t>{}(key.material) + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    hash ^= static_cast<size_t>(key.guide) + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    return hash;
  }
};

bool copy_float_components(Value const &value, std::vector<float> &out)
{
  lightusd::next::ArrayScratch<float> floats;
  lightusd::next::ArrayView<float> view;
  if (lightusd::next::GetFloatArrayView(value, &floats, &view) && !view.empty()) {
    out.assign(view.begin(), view.end());
    return true;
  }

  lightusd::next::ArrayScratch<double> doubles;
  lightusd::next::ArrayView<double> wide;
  if (lightusd::next::GetDoubleArrayView(value, &doubles, &wide) && !wide.empty()) {
    out.resize(wide.size);
    for (size_t i = 0; i < wide.size; ++i) {
      out[i] = static_cast<float>(wide[i]);
    }
    return true;
  }

  // point3h / normal3h / texcoord2h keep their half role after materialize, but
  // the storage is widened to float. as_float_array() rejects that role.
  if (value.is_array() &&
      lightusd::next::GetComponentType(value.type_id()) == lightusd::next::TypeId::Half) {
    size_t const components = lightusd::next::GetComponentCount(value.type_id());
    if (components == 0) {
      return false;
    }
    size_t const elements = value.array_size();
    if (elements == 0 || elements > (std::numeric_limits<size_t>::max)() / components) {
      return false;
    }
    float const *data = static_cast<float const *>(value.raw_data());
    if (data == nullptr) {
      return false;
    }
    out.assign(data, data + elements * components);
    return true;
  }
  return false;
}

bool copy_index_components(Value const &value, std::vector<int> &out)
{
  lightusd::next::ArrayScratch<int32_t> ints;
  lightusd::next::ArrayView<int32_t> view;
  if (lightusd::next::GetIntArrayView(value, &ints, &view) && !view.empty()) {
    out.assign(view.begin(), view.end());
    return true;
  }

  lightusd::next::ArrayScratch<int64_t> wide;
  lightusd::next::ArrayView<int64_t> view64;
  if (lightusd::next::GetInt64ArrayView(value, &wide, &view64) && !view64.empty()) {
    out.resize(view64.size);
    for (size_t i = 0; i < view64.size; ++i) {
      int64_t const index = view64[i];
      if (index < std::numeric_limits<int>::min() || index > std::numeric_limits<int>::max()) {
        return false;
      }
      out[i] = static_cast<int>(index);
    }
    return true;
  }
  return false;
}

std::vector<float> attribute_floats(UsdPrim const &prim, char const *name)
{
  std::vector<float> out;
  if (Value const *value = prim.GetPropertyValue(name)) {
    copy_float_components(*value, out);
  }
  return out;
}

std::vector<int> topology_ints(UsdPrim const &prim, char const *name)
{
  std::vector<int> out;
  if (Value const *value = prim.GetPropertyValue(name)) {
    if (!copy_index_components(*value, out)) {
      out.clear();
    }
  }
  return out;
}

bool extract_mesh_geometry(UsdPrim const &prim, MeshGeometryScratch &scratch, Options options)
{
  ZoneScopedN("USD extract mesh");
  lightusd::next::UsdGeomMesh geom(prim);
  if (!geom.IsValid()) {
    return false;
  }

  std::vector<float> points = geom.GetPoints();
  if (points.empty()) {
    points = attribute_floats(prim, "points");
  }
  if (points.size() < 3 || points.size() % 3 != 0) {
    return false;
  }
  std::vector<int> face_vertex_counts = geom.GetFaceVertexCounts();
  if (face_vertex_counts.empty()) {
    face_vertex_counts = topology_ints(prim, "faceVertexCounts");
  }
  std::vector<int> face_vertex_indices = geom.GetFaceVertexIndices();
  if (face_vertex_indices.empty()) {
    face_vertex_indices = topology_ints(prim, "faceVertexIndices");
  }
  if (face_vertex_counts.empty()) {
    return false;
  }

  size_t const vertex_count = points.size() / 3;
  scratch.positions.clear();
  scratch.positions.reserve(vertex_count);
  for (size_t i = 0; i < vertex_count; ++i) {
    scratch.positions.push_back(Position{points[i * 3 + 0], points[i * 3 + 1], points[i * 3 + 2]});
  }
  scratch.face_vertex_counts = std::move(face_vertex_counts);
  scratch.face_vertex_indices = std::move(face_vertex_indices);

  long long corner_sum = 0;
  for (int count : scratch.face_vertex_counts) {
    if (count < 0) {
      return false;
    }
    corner_sum += count;
  }
  if (corner_sum != static_cast<long long>(scratch.face_vertex_indices.size())) {
    return false;
  }
  for (int index : scratch.face_vertex_indices) {
    if (index < 0 || static_cast<size_t>(index) >= vertex_count) {
      return false;
    }
  }

  scratch.normals_xyz.clear();
  scratch.uv_xy.clear();
  if (is_enabled(options, Options::LoadMeshAttributes)) {
    // Only vertex-sized arrays are consumed. Face-varying data is left unused,
    // matching the previous importer.
    std::vector<float> normals = geom.GetNormals();
    if (normals.empty()) {
      normals = attribute_floats(prim, "normals");
    }
    if (normals.size() == points.size()) {
      scratch.normals_xyz = std::move(normals);
    }
    std::vector<float> uvs = geom.GetUVs();
    if (uvs.empty()) {
      uvs = attribute_floats(prim, "primvars:st");
    }
    if (uvs.empty()) {
      uvs = attribute_floats(prim, "primvars:uv");
    }
    if (uvs.size() == vertex_count * 2) {
      scratch.uv_xy = std::move(uvs);
    }
  }
  return true;
}

void finalize_mesh_from_scratch(MeshGeometryScratch const &scratch, Mesh &mesh, Options options)
{
  ZoneScopedN("USD finalize mesh");
  mesh.positions = scratch.positions;
  triangulate_faces_from_counts(scratch.face_vertex_counts.data(),
      scratch.face_vertex_counts.size(),
      scratch.face_vertex_indices.data(),
      mesh.indices);
  if (mesh.indices.empty()) {
    mesh = Mesh{};
    return;
  }

  mesh.lods.clear();
  mesh.lods.emplace_back(IndexSpan(mesh.indices.data(), mesh.indices.size()), IndexSpan());

  mesh.attributes.is_color_present = 0;
  mesh.attributes.is_normal_present = 0;
  mesh.attributes.is_tangent_present = 0;
  mesh.attributes.is_bitangent_present = 0;
  mesh.attributes.is_texcoord_present = 0;

  if (is_enabled(options, Options::LoadMeshAttributes)) {
    size_t const n = mesh.positions.size();
    if (!scratch.normals_xyz.empty() && scratch.normals_xyz.size() == n * 3) {
      mesh.attributes.resize(n);
      mesh.attributes.is_normal_present = 1;
      for (size_t i = 0; i < n; ++i) {
        mesh.attributes[i].normal = {scratch.normals_xyz[i * 3 + 0],
            scratch.normals_xyz[i * 3 + 1],
            scratch.normals_xyz[i * 3 + 2]};
      }
    }
    if (!scratch.uv_xy.empty() && scratch.uv_xy.size() == n * 2) {
      if (mesh.attributes.size() != n) {
        mesh.attributes.resize(n);
      }
      mesh.attributes.is_texcoord_present = 1;
      for (size_t i = 0; i < n; ++i) {
        mesh.attributes[i].texcoord = {scratch.uv_xy[i * 2 + 0], scratch.uv_xy[i * 2 + 1]};
      }
    }
  }

  if (mesh.positions.empty()) {
    return;
  }

  auto min_pos = mesh.positions[0];
  auto max_pos = mesh.positions[0];
  for (auto const &pos : mesh.positions) {
    min_pos[0] = std::min(min_pos[0], pos[0]);
    min_pos[1] = std::min(min_pos[1], pos[1]);
    min_pos[2] = std::min(min_pos[2], pos[2]);
    max_pos[0] = std::max(max_pos[0], pos[0]);
    max_pos[1] = std::max(max_pos[1], pos[1]);
    max_pos[2] = std::max(max_pos[2], pos[2]);
  }
  mesh.aabb.min = {min_pos[0], min_pos[1], min_pos[2]};
  mesh.aabb.max = {max_pos[0], max_pos[1], max_pos[2]};

  mr::Vec3f center(0, 0, 0);
  for (auto const &p : mesh.positions) {
    center += mr::Vec3f(p[0], p[1], p[2]);
  }
  float const inv_n = 1.f / static_cast<float>(mesh.positions.size());
  center = mr::Vec3f(center.x() * inv_n, center.y() * inv_n, center.z() * inv_n);
  float r2 = 0.f;
  for (auto const &p : mesh.positions) {
    float const dx = p[0] - center.x();
    float const dy = p[1] - center.y();
    float const dz = p[2] - center.z();
    r2 = std::max(r2, dx * dx + dy * dy + dz * dz);
  }
  mesh.bounding_sphere.center(center);
  mesh.bounding_sphere.radius(std::sqrt(r2));
}

void append_connected_texture(Stage const &stage,
    std::string const &connection,
    TextureType type,
    std::filesystem::path const &stage_dir,
    Options options,
    std::vector<TextureData> &out)
{
  if (connection.empty()) {
    return;
  }
  UsdPrim shader = stage.GetPrimAtPath(prim_path_from_connection(connection));
  lightusd::next::UVTextureData texture;
  if (!lightusd::next::GetUVTextureData(stage, shader, &texture) || texture.file.empty()) {
    return;
  }
  std::filesystem::path image_path = texture.file;
  if (image_path.is_relative()) {
    uint32_t anchor_id = 0;
    if (lightusd::next::PrimSpec const *spec = shader.GetPrimSpec()) {
      anchor_id = spec->asset_anchor_id();
    }
    std::string const anchored = lightusd::next::ResolveAssetAnchorPath(texture.file, anchor_id);
    std::filesystem::path const anchored_path(anchored);
    if (!anchored.empty() && anchored_path.is_absolute()) {
      image_path = anchored_path;
    }
    else {
      image_path = stage_dir / image_path;
    }
  }
  auto image = load_image_from_file_path(image_path, options);
  if (!image.has_value()) {
    MR_WARNING("USD: failed to load texture {}", image_path.string());
    return;
  }
  out.emplace_back(std::move(*image),
      type,
      SamplerData{vk::Filter::eLinear, vk::Filter::eLinear},
      image_path.filename().string());
}

std::optional<UsdPrim> find_preview_surface(Stage const &stage, UsdPrim const &material)
{
  std::string const surface = lightusd::next::GetSurfaceShader(stage, material);
  if (!surface.empty()) {
    UsdPrim shader = stage.GetPrimAtPath(surface);
    if (lightusd::next::IsPreviewSurface(shader)) {
      return shader;
    }
  }
  for (UsdPrim const &child : material.GetChildren()) {
    if (lightusd::next::IsPreviewSurface(child)) {
      return child;
    }
  }
  return std::nullopt;
}

MaterialData blank_material(Color const &base)
{
  MaterialData material{};
  material.constants.base_color_factor = base;
  material.constants.emissive_color = Color(0.f, 0.f, 0.f, 1.f);
  material.constants.emissive_strength = 1.f;
  material.constants.normal_map_intensity = 1.f;
  material.constants.roughness_factor = 0.5f;
  material.constants.metallic_factor = 0.f;
  return material;
}

MaterialData build_material(Stage const &stage,
    UsdPrim const &material,
    std::filesystem::path const &stage_dir,
    Options options)
{
  if (!is_enabled(options, Options::LoadMaterials)) {
    return blank_material(Color(0.8f, 0.8f, 0.8f, 1.f));
  }
  auto preview = find_preview_surface(stage, material);
  if (!preview) {
    return blank_material(Color(0.8f, 0.8f, 0.8f, 1.f));
  }

  MaterialData result = blank_material(Color(1.f, 1.f, 1.f, 1.f));
  float color[3];
  if (authored_vec3(*preview, "inputs:diffuseColor", color)) {
    result.constants.base_color_factor = Color(color[0], color[1], color[2], 1.f);
  }
  if (authored_vec3(*preview, "inputs:emissiveColor", color)) {
    result.constants.emissive_color = Color(color[0], color[1], color[2], 1.f);
  }
  if (auto metallic = authored_float(*preview, "inputs:metallic")) {
    result.constants.metallic_factor = *metallic;
  }
  if (auto roughness = authored_float(*preview, "inputs:roughness")) {
    result.constants.roughness_factor = *roughness;
  }

  lightusd::next::PreviewSurfaceData preview_data;
  if (lightusd::next::GetPreviewSurfaceData(stage, *preview, &preview_data)) {
    struct TexIn {
      std::string const *connection;
      TextureType type;
    };
    TexIn const inputs[] = {
        {&preview_data.diffuse_texture, TextureType::BaseColor},
        {&preview_data.normal_texture, TextureType::NormalMap},
        {&preview_data.metallic_texture, TextureType::RoughnessMetallic},
        {&preview_data.roughness_texture, TextureType::RoughnessMetallic},
        {&preview_data.emissive_texture, TextureType::EmissiveColor},
    };
    for (auto const &input : inputs) {
      append_connected_texture(stage, *input.connection, input.type, stage_dir, options, result.textures);
    }
  }
  return result;
}

void append_light(Stage const &stage, UsdPrim const &prim, Model &model)
{
  using lightusd::next::LightType;
  LightType const type = lightusd::next::GetLightType(prim);
  if (type == LightType::Unknown || type == LightType::DomeLight) {
    return;
  }

  lightusd::next::LightData data;
  if (!lightusd::next::GetLightData(stage, prim, &data)) {
    data = lightusd::next::LightData{};
  }
  float const intensity = lux_effective_intensity(data.intensity, data.exposure);
  if (type == LightType::DistantLight) {
    model.lights.directionals.emplace_back(data.color[0], data.color[1], data.color[2], intensity);
    return;
  }
  if (type == LightType::SphereLight) {
    if (auto cone = authored_float(prim, "inputs:shaping:cone:angle")) {
      if (*cone > 0.f && *cone < 179.f) {
        float const outer = *cone * static_cast<float>(std::acos(-1.0) / 180.0);
        model.lights.spots.emplace_back(
            data.color[0], data.color[1], data.color[2], intensity, outer * 0.9f, outer);
        return;
      }
    }
  }
  model.lights.points.emplace_back(data.color[0], data.color[1], data.color[2], intensity);
}

void append_camera(UsdPrim const &prim, RowMatrix const &world, Model &model)
{
  CameraData camera{};
  camera.name = prim.GetName();
  camera.world_from_camera = transform_from_row_major(world);
  // UsdGeomCamera schema fallbacks. UsdAttribute::Get returned these when the
  // opinion was not authored on a Camera prim.
  camera.perspective = true;
  camera.focal_length_mm = 50.f;
  camera.horizontal_aperture_mm = 20.955f;
  camera.vertical_aperture_mm = 15.2908f;
  camera.clipping_range_near = 1.f;
  camera.clipping_range_far = 1000000.f;

  if (auto focal = authored_float(prim, "focalLength")) {
    camera.focal_length_mm = *focal;
  }
  if (auto horizontal = authored_float(prim, "horizontalAperture")) {
    camera.horizontal_aperture_mm = *horizontal;
  }
  if (auto vertical = authored_float(prim, "verticalAperture")) {
    camera.vertical_aperture_mm = *vertical;
  }
  if (Value const *clip = prim.GetPropertyValue("clippingRange")) {
    if (float const *range = clip->as_float2()) {
      camera.clipping_range_near = range[0];
      camera.clipping_range_far = range[1];
    }
    else if (double const *range = clip->as_double2()) {
      camera.clipping_range_near = static_cast<float>(range[0]);
      camera.clipping_range_far = static_cast<float>(range[1]);
    }
  }
  if (Value const *projection = prim.GetPropertyValue("projection")) {
    camera.perspective = projection->as_token() != "orthographic";
  }
  model.cameras.push_back(std::move(camera));
}

std::filesystem::path resolve_usd_asset_path(std::filesystem::path const &path)
{
  std::error_code ec;
  std::filesystem::path const canonical = std::filesystem::weakly_canonical(path, ec);
  if (!ec) {
    return canonical;
  }
  ec.clear();
  std::filesystem::path const absolute = std::filesystem::absolute(path, ec);
  if (!ec) {
    return absolute;
  }
  return path;
}

bool load_usd_into_model(Model &model, std::filesystem::path const &path, Options options)
{
  ZoneScopedN("load_usd_into_model");

  std::filesystem::path const asset_path = resolve_usd_asset_path(path);
  Stage stage;
  std::string warn;
  std::string err;
  if (!lightusd::next::LoadUSDComposed(asset_path.string(), &stage, &warn, &err)) {
    MR_ERROR("Failed to open USD stage: {} ({})", asset_path.string(), err);
    return false;
  }
  if (!warn.empty()) {
    MR_WARNING("USD: {}", warn);
  }

  RowMatrix const up_correction = stage_up_axis_correction(stage);
  std::filesystem::path const stage_dir = asset_path.parent_path();

  std::vector<UsdPrim> material_prims;
  std::unordered_map<std::string, size_t> material_index_by_path;

  auto collect_materials = [&](auto const &self, UsdPrim const &prim) -> void {
    if (!prim_is_visited(prim)) {
      return;
    }
    if (lightusd::next::IsMaterial(prim)) {
      std::string const key = prim.GetPath().str();
      if (material_index_by_path.emplace(key, material_prims.size() + 1).second) {
        material_prims.push_back(prim);
      }
    }
    for (UsdPrim const &child : prim.GetChildren()) {
      self(self, child);
    }
  };

  std::vector<MeshBuildItem> mesh_items;
  std::unordered_map<GeometryKey, size_t, GeometryKeyHash> geometry_slot;
  constexpr size_t rejected_geometry = static_cast<size_t>(-1);
  auto walk_scene = [&](auto const &self, UsdPrim const &prim, RowMatrix const &parent_world) -> void {
    if (!prim_is_visited(prim)) {
      return;
    }
    RowMatrix const local = local_matrix(prim);
    // !resetXformStack! drops the parent chain and keeps the stage up-axis correction.
    RowMatrix const &inherited =
        lightusd::next::HasResetXformStack(prim) ? up_correction : parent_world;
    RowMatrix world{};
    multiply_row_major(local, inherited, world);

    if (lightusd::next::IsMesh(prim)) {
      size_t material_index = 0;
      bool const guide = is_guide_purpose(prim);
      std::string const bound =
          lightusd::next::GetInheritedBoundMaterialPath(stage, prim.GetPath().str());
      if (!bound.empty()) {
        auto it = material_index_by_path.find(bound);
        if (it == material_index_by_path.end()) {
          UsdPrim bound_material = stage.GetPrimAtPath(bound);
          if (bound_material.IsValid() && lightusd::next::IsMaterial(bound_material)) {
            material_index = material_prims.size() + 1;
            material_index_by_path.emplace(bound, material_index);
            material_prims.push_back(bound_material);
          }
        }
        else {
          material_index = it->second;
        }
      }

      void const *spec = prim.GetPrimSpec();
      GeometryKey const key{spec, material_index, guide};
      bool const share = spec != nullptr;
      auto const found = share ? geometry_slot.find(key) : geometry_slot.end();
      if (found != geometry_slot.end()) {
        if (found->second != rejected_geometry) {
          mesh_items[found->second].worlds.push_back(world);
        }
      }
      else {
        MeshBuildItem item;
        item.name = prim.GetName();
        item.material_index = material_index;
        item.guide = guide;
        if (!extract_mesh_geometry(prim, item.scratch, options)) {
          if (share) {
            geometry_slot.emplace(key, rejected_geometry);
          }
        }
        else {
          item.worlds.push_back(world);
          if (share) {
            geometry_slot.emplace(key, mesh_items.size());
          }
          mesh_items.push_back(std::move(item));
        }
      }
    }
    else if (lightusd::next::IsCamera(prim)) {
      append_camera(prim, world, model);
    }
    else if (lightusd::next::IsLight(prim)) {
      append_light(stage, prim, model);
    }

    for (UsdPrim const &child : prim.GetChildren()) {
      self(self, child, world);
    }
  };

  for (UsdPrim const &root : stage.GetRootPrims()) {
    collect_materials(collect_materials, root);
  }
  for (UsdPrim const &root : stage.GetRootPrims()) {
    walk_scene(walk_scene, root, up_correction);
  }

  model.materials.resize(material_prims.size() + 1);
  model.materials[0] = blank_material(Color(1.f, 1.f, 1.f, 1.f));
  {
    ZoneScopedN("USD convert materials");
    tbb::parallel_for(size_t{0}, material_prims.size(), [&](size_t i) {
      model.materials[i + 1] = build_material(stage, material_prims[i], stage_dir, options);
    });
  }

  bool const any_non_guide = std::any_of(mesh_items.begin(), mesh_items.end(), [](MeshBuildItem const &item) {
    return !item.guide;
  });
  if (any_non_guide) {
    mesh_items.erase(std::remove_if(mesh_items.begin(),
                         mesh_items.end(),
                         [](MeshBuildItem const &item) { return item.guide; }),
        mesh_items.end());
  }

  {
    std::vector<MeshBuildItem> split;
    split.reserve(mesh_items.size());
    for (MeshBuildItem &item : mesh_items) {
      if (item.worlds.size() <= max_transforms_per_mesh) {
        split.push_back(std::move(item));
        continue;
      }
      for (size_t offset = 0; offset < item.worlds.size(); offset += max_transforms_per_mesh) {
        size_t const end = std::min(offset + max_transforms_per_mesh, item.worlds.size());
        MeshBuildItem part;
        part.name = item.name;
        part.material_index = item.material_index;
        part.guide = item.guide;
        bool const last = end == item.worlds.size();
        part.scratch = last ? std::move(item.scratch) : item.scratch;
        part.worlds.assign(item.worlds.begin() + static_cast<std::ptrdiff_t>(offset),
            item.worlds.begin() + static_cast<std::ptrdiff_t>(end));
        split.push_back(std::move(part));
      }
    }
    mesh_items = std::move(split);
  }

  model.meshes.resize(mesh_items.size());
  {
    ZoneScopedN("USD convert meshes");
    tbb::parallel_for(size_t{0}, mesh_items.size(), [&](size_t i) {
      Mesh &mesh = model.meshes[i];
      MeshBuildItem const &item = mesh_items[i];
      finalize_mesh_from_scratch(item.scratch, mesh, options);
      if (mesh.indices.empty()) {
        return;
      }
      mesh.name = item.name;
      mesh.transforms.reserve(item.worlds.size());
      for (RowMatrix const &world_matrix : item.worlds) {
        mesh.transforms.push_back(transform_from_row_major(world_matrix));
      }
      mesh.material = item.material_index;
    });
  }

  model.meshes.erase(std::remove_if(model.meshes.begin(),
                         model.meshes.end(),
                         [](Mesh const &mesh) { return mesh.indices.empty(); }),
      model.meshes.end());
  return true;
}

} // namespace

void add_usd_loader_nodes(FlowGraph &graph, const Options &options)
{
  ZoneScoped;

  graph.asset_loader = std::make_unique<tbb::flow::input_node<void *>>(
      graph.graph, [&graph, &options](oneapi::tbb::flow_control &fc) -> void * {
        if (graph.model) {
          fc.stop();
          return nullptr;
        }

        ZoneScoped;
        graph.model = std::make_unique<Model>();
        if (!load_usd_into_model(*graph.model, graph.path, options)) {
          graph.model.reset();
          fc.stop();
          return nullptr;
        }

        return usd_pipeline_token();
      });

  graph.meshes_load = std::make_unique<tbb::flow::function_node<void *, void *>>(
      graph.graph, tbb::flow::unlimited, [](void *token) -> void * { return token; });

  graph.materials_load = std::make_unique<tbb::flow::function_node<void *>>(
      graph.graph, tbb::flow::unlimited, [](void *) {});

  graph.lights_load =
      std::make_unique<tbb::flow::function_node<void *>>(graph.graph, tbb::flow::unlimited, [](void *) {});

  tbb::flow::make_edge(*graph.asset_loader, *graph.meshes_load);
  tbb::flow::make_edge(*graph.asset_loader, *graph.materials_load);
  tbb::flow::make_edge(*graph.asset_loader, *graph.lights_load);
}

} // namespace importer
} // namespace mr
