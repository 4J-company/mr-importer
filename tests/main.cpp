#include <gtest/gtest.h>
#include <mr-importer/importer.hpp>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace {

fs::path data_file(char const *name)
{
  return fs::path(__FILE__).parent_path() / "data" / name;
}

mr::importer::Options material_options()
{
  return mr::importer::Options(mr::importer::Options::LoadMaterials |
                               mr::importer::Options::LoadMeshAttributes |
                               mr::importer::Options::Allow3ComponentImages |
                               mr::importer::Options::Allow4ComponentImages);
}

float translation(mr::importer::Transform const &transform, int axis)
{
  return transform[static_cast<size_t>(axis)][3];
}

mr::importer::Mesh const *find_mesh(mr::importer::Model const &model, std::string const &name)
{
  for (auto const &mesh : model.meshes) {
    if (mesh.name == name) {
      return &mesh;
    }
  }
  return nullptr;
}

} // namespace

TEST(UsdImport, TriangleMesh)
{
  auto model = mr::importer::import(data_file("triangle.usda"), mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  ASSERT_FALSE(model->meshes.empty());
  EXPECT_GE(model->meshes.front().indices.size(), 3u);
  EXPECT_FALSE(model->materials.empty());
  EXPECT_EQ(model->meshes.front().name, "Triangle");
  EXPECT_EQ(model->meshes.front().material, 0u);
}

TEST(UsdImport, MissingFile)
{
  auto model = mr::importer::import(data_file("does-not-exist.usda"), mr::importer::Options::None);
  EXPECT_FALSE(model.has_value());
}

TEST(UsdImport, QuadAndNgonTriangulation)
{
  auto model = mr::importer::import(data_file("quad.usda"), mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  auto const *quad = find_mesh(*model, "Quad");
  auto const *ngon = find_mesh(*model, "Ngon");
  ASSERT_NE(quad, nullptr);
  ASSERT_NE(ngon, nullptr);
  ASSERT_EQ(quad->indices.size(), 6u);
  EXPECT_EQ(quad->indices[0], 0u);
  EXPECT_EQ(quad->indices[1], 1u);
  EXPECT_EQ(quad->indices[2], 2u);
  EXPECT_EQ(quad->indices[3], 0u);
  EXPECT_EQ(quad->indices[4], 2u);
  EXPECT_EQ(quad->indices[5], 3u);
  EXPECT_EQ(ngon->indices.size(), 9u);
}

TEST(UsdImport, HierarchyTransform)
{
  auto model = mr::importer::import(data_file("hierarchy.usda"), mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  auto const *mesh = find_mesh(*model, "Triangle");
  ASSERT_NE(mesh, nullptr);
  ASSERT_EQ(mesh->transforms.size(), 1u);
  EXPECT_NEAR(translation(mesh->transforms[0], 0), 1.f, 1e-5f);
  EXPECT_NEAR(translation(mesh->transforms[0], 1), 2.f, 1e-5f);
  EXPECT_NEAR(translation(mesh->transforms[0], 2), 0.f, 1e-5f);
  EXPECT_NEAR(mesh->positions[0][0], 0.f, 1e-5f);
}

TEST(UsdImport, ZUpCorrectionIsTransformOnly)
{
  auto model = mr::importer::import(data_file("zup.usda"), mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  auto const *mesh = find_mesh(*model, "Marker");
  ASSERT_NE(mesh, nullptr);
  ASSERT_EQ(mesh->transforms.size(), 1u);
  EXPECT_NEAR(mesh->positions[0][0], 0.f, 1e-5f);
  EXPECT_NEAR(mesh->positions[0][1], 0.f, 1e-5f);
  EXPECT_NEAR(mesh->positions[0][2], 1.f, 1e-5f);
  EXPECT_NEAR(translation(mesh->transforms[0], 0), 0.f, 1e-4f);
  EXPECT_NEAR(translation(mesh->transforms[0], 1), 5.f, 1e-4f);
  EXPECT_NEAR(translation(mesh->transforms[0], 2), 0.f, 1e-4f);
}

TEST(UsdImport, VertexAttributes)
{
  auto model = mr::importer::import(data_file("attributes.usda"), material_options());
  ASSERT_TRUE(model.has_value());
  auto const *mesh = find_mesh(*model, "Attributed");
  ASSERT_NE(mesh, nullptr);
  EXPECT_TRUE(mesh->attributes.is_normal_present);
  EXPECT_TRUE(mesh->attributes.is_texcoord_present);
  ASSERT_EQ(mesh->attributes.size(), 3u);
  EXPECT_NEAR(mesh->attributes[0].normal[1], 1.f, 1e-5f);
  EXPECT_NEAR(mesh->attributes[0].texcoord.x(), 0.25f, 1e-5f);
  EXPECT_NEAR(mesh->attributes[0].texcoord.y(), 0.75f, 1e-5f);
}

TEST(UsdImport, AttributesSkippedWithoutOption)
{
  auto model = mr::importer::import(data_file("attributes.usda"), mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  auto const *mesh = find_mesh(*model, "Attributed");
  ASSERT_NE(mesh, nullptr);
  EXPECT_FALSE(mesh->attributes.is_normal_present);
  EXPECT_FALSE(mesh->attributes.is_texcoord_present);
}

TEST(UsdImport, PreviewSurfaceAndBindings)
{
  auto model = mr::importer::import(data_file("preview.usda"), material_options());
  ASSERT_TRUE(model.has_value());
  ASSERT_EQ(model->materials.size(), 3u);
  EXPECT_NEAR(model->materials[0].constants.base_color_factor.r(), 1.f, 1e-5f);

  auto const *bound = find_mesh(*model, "Bound");
  auto const *child = find_mesh(*model, "Child");
  auto const *unbound = find_mesh(*model, "Unbound");
  ASSERT_NE(bound, nullptr);
  ASSERT_NE(child, nullptr);
  ASSERT_NE(unbound, nullptr);
  EXPECT_EQ(unbound->material, 0u);
  ASSERT_LT(bound->material, model->materials.size());
  ASSERT_LT(child->material, model->materials.size());
  EXPECT_NE(bound->material, child->material);

  auto const &painted = model->materials[bound->material].constants;
  EXPECT_NEAR(painted.base_color_factor.r(), 0.2f, 1e-5f);
  EXPECT_NEAR(painted.base_color_factor.g(), 0.4f, 1e-5f);
  EXPECT_NEAR(painted.base_color_factor.b(), 0.6f, 1e-5f);
  EXPECT_NEAR(painted.emissive_color.r(), 0.1f, 1e-5f);
  EXPECT_NEAR(painted.metallic_factor, 0.8f, 1e-5f);
  EXPECT_NEAR(painted.roughness_factor, 0.25f, 1e-5f);

  auto const &rough = model->materials[child->material].constants;
  EXPECT_NEAR(rough.base_color_factor.r(), 1.f, 1e-5f);
  EXPECT_NEAR(rough.roughness_factor, 0.3f, 1e-5f);
}

TEST(UsdImport, MaterialsDisabledKeepsDefault)
{
  auto model = mr::importer::import(data_file("preview.usda"), mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  ASSERT_GE(model->materials.size(), 2u);
  EXPECT_NEAR(model->materials[1].constants.base_color_factor.r(), 0.8f, 1e-5f);
  EXPECT_TRUE(model->materials[1].textures.empty());
}

TEST(UsdImport, RelativePreviewTexture)
{
  auto model = mr::importer::import(data_file("textured.usda"), material_options());
  ASSERT_TRUE(model.has_value());
  auto const *mesh = find_mesh(*model, "Quad");
  ASSERT_NE(mesh, nullptr);
  ASSERT_LT(mesh->material, model->materials.size());
  auto const &textures = model->materials[mesh->material].textures;
  ASSERT_EQ(textures.size(), 1u);
  EXPECT_EQ(textures[0].type, mr::importer::TextureType::BaseColor);
  EXPECT_EQ(textures[0].name, "white.png");
  EXPECT_GT(textures[0].image.width, 0);
  EXPECT_GT(textures[0].image.height, 0);
}

TEST(UsdImport, SublayerTextureUsesAuthoringDirectory)
{
  auto model = mr::importer::import(data_file("anchored/root.usda"), material_options());
  ASSERT_TRUE(model.has_value());
  auto const *mesh = find_mesh(*model, "Quad");
  ASSERT_NE(mesh, nullptr);
  ASSERT_LT(mesh->material, model->materials.size());
  auto const &textures = model->materials[mesh->material].textures;
  ASSERT_EQ(textures.size(), 1u);
  EXPECT_EQ(textures[0].name, "white.png");
  EXPECT_GT(textures[0].image.width, 0);
}

TEST(UsdImport, RotateZYXIsNotIdentity)
{
  auto model = mr::importer::import(data_file("rotate_zyx.usda"), mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  auto const *mesh = find_mesh(*model, "Spun");
  ASSERT_NE(mesh, nullptr);
  ASSERT_EQ(mesh->transforms.size(), 1u);
  auto const &transform = mesh->transforms[0];
  EXPECT_NEAR(transform[0][0], 0.f, 1e-4f);
  EXPECT_NEAR(transform[0][1], -1.f, 1e-4f);
  EXPECT_NEAR(transform[1][0], 1.f, 1e-4f);
  EXPECT_NEAR(transform[1][1], 0.f, 1e-4f);
  EXPECT_NEAR(translation(transform, 0), 0.f, 1e-4f);
}

TEST(UsdImport, ResetXformStackDropsParent)
{
  auto model = mr::importer::import(data_file("reset.usda"), mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  auto const *mesh = find_mesh(*model, "Reset");
  ASSERT_NE(mesh, nullptr);
  ASSERT_EQ(mesh->transforms.size(), 1u);
  EXPECT_NEAR(translation(mesh->transforms[0], 0), 2.f, 1e-4f);
  EXPECT_NEAR(translation(mesh->transforms[0], 1), 0.f, 1e-4f);
  EXPECT_NEAR(translation(mesh->transforms[0], 2), 0.f, 1e-4f);
}

TEST(UsdImport, CameraAndLights)
{
  auto model = mr::importer::import(data_file("camera_lights.usda"), mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  ASSERT_EQ(model->cameras.size(), 1u);
  EXPECT_EQ(model->cameras[0].name, "Cam");
  EXPECT_TRUE(model->cameras[0].perspective);
  EXPECT_NEAR(model->cameras[0].focal_length_mm, 35.f, 1e-4f);
  EXPECT_NEAR(model->cameras[0].horizontal_aperture_mm, 36.f, 1e-4f);
  EXPECT_NEAR(model->cameras[0].vertical_aperture_mm, 24.f, 1e-4f);
  EXPECT_NEAR(model->cameras[0].clipping_range_near, 0.1f, 1e-4f);
  EXPECT_NEAR(model->cameras[0].clipping_range_far, 1000.f, 1e-3f);

  ASSERT_EQ(model->lights.directionals.size(), 1u);
  EXPECT_NEAR(model->lights.directionals[0].color().r(), 0.5f, 1e-5f);
  EXPECT_NEAR(model->lights.directionals[0].intensity(), 4.f, 1e-4f);

  ASSERT_EQ(model->lights.spots.size(), 1u);
  float const outer = 30.f * static_cast<float>(std::acos(-1.0) / 180.0);
  EXPECT_NEAR(model->lights.spots[0].outer_cone_angle, outer, 1e-4f);
  EXPECT_NEAR(model->lights.spots[0].inner_cone_angle, outer * 0.9f, 1e-4f);
  EXPECT_NEAR(model->lights.spots[0].color().r(), 1.f, 1e-5f);
  EXPECT_NEAR(model->lights.spots[0].intensity(), 4.f, 1e-4f);

  ASSERT_EQ(model->lights.points.size(), 2u);
  EXPECT_NEAR(model->lights.points[0].intensity(), 3.f, 1e-4f);
  EXPECT_NEAR(model->lights.points[1].intensity(), 1.5f, 1e-4f);
}

TEST(UsdImport, GuidePurpose)
{
  auto dropped = mr::importer::import(data_file("guide.usda"), mr::importer::Options::None);
  ASSERT_TRUE(dropped.has_value());
  ASSERT_EQ(dropped->meshes.size(), 1u);
  EXPECT_EQ(dropped->meshes[0].name, "Real");

  auto kept = mr::importer::import(data_file("guide_only.usda"), mr::importer::Options::None);
  ASSERT_TRUE(kept.has_value());
  ASSERT_EQ(kept->meshes.size(), 1u);
  EXPECT_EQ(kept->meshes[0].name, "Helper");
}

TEST(UsdImport, SublayerComposition)
{
  auto model = mr::importer::import(data_file("composed.usda"), mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  auto const *mesh = find_mesh(*model, "Triangle");
  ASSERT_NE(mesh, nullptr);
  EXPECT_EQ(mesh->indices.size(), 3u);
}

TEST(UsdImport, RejectsInconsistentTopology)
{
  auto model = mr::importer::import(data_file("broken.usda"), mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  EXPECT_TRUE(model->meshes.empty());
  EXPECT_FALSE(model->materials.empty());
}

TEST(UsdImport, ParallelMeshesKeepIndependentSlots)
{
  fs::path const dir = fs::temp_directory_path() /
                       ("mr-importer-parallel-" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(dir);
  struct Cleanup {
    fs::path dir;
    ~Cleanup()
    {
      std::error_code ec;
      fs::remove_all(dir, ec);
    }
  } cleanup{dir};
  fs::path const path = dir / "scene.usda";
  {
    std::ofstream out(path);
    ASSERT_TRUE(out.is_open());
    out << "#usda 1.0\n(\n    upAxis = \"Y\"\n)\n\n";
    for (int i = 0; i < 8; ++i) {
      out << "def Material \"Mat" << i << "\"\n{\n";
      out << "    token outputs:surface.connect = </Mat" << i << "/Preview.outputs:surface>\n";
      out << "    def Shader \"Preview\"\n    {\n";
      out << "        uniform token info:id = \"UsdPreviewSurface\"\n";
      out << "        color3f inputs:diffuseColor = (" << (i + 1) / 10.f << ", 0, 0)\n";
      out << "    }\n}\n\n";
    }
    out << "def Xform \"World\"\n{\n";
    for (int i = 0; i < 32; ++i) {
      int const material = i % 8;
      out << "    def Mesh \"M" << i << "\"\n    {\n";
      out << "        int[] faceVertexCounts = [3]\n";
      out << "        int[] faceVertexIndices = [0, 1, 2]\n";
      out << "        point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, " << i << ")]\n";
      out << "        rel material:binding = </Mat" << material << ">\n";
      out << "    }\n";
    }
    out << "}\n";
  }

  auto model = mr::importer::import(path, material_options());
  ASSERT_TRUE(model.has_value());
  ASSERT_EQ(model->meshes.size(), 32u);
  ASSERT_EQ(model->materials.size(), 9u);
  for (int i = 0; i < 32; ++i) {
    auto const *mesh = find_mesh(*model, "M" + std::to_string(i));
    ASSERT_NE(mesh, nullptr);
    EXPECT_EQ(mesh->indices.size(), 3u);
    EXPECT_NEAR(mesh->positions[2][2], static_cast<float>(i), 1e-4f);
    ASSERT_LT(mesh->material, model->materials.size());
    EXPECT_NEAR(model->materials[mesh->material].constants.base_color_factor.r(),
        (i % 8 + 1) / 10.f,
        1e-4f);
  }
}

TEST(UsdImport, NativeInstancesShareGeometry)
{
  auto model = mr::importer::import(data_file("instances.usda"), mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  ASSERT_LE(model->meshes.size(), 2u);
  ASSERT_FALSE(model->meshes.empty());
  std::size_t transforms = 0;
  bool saw_origin = false;
  bool saw_a = false;
  bool saw_b = false;
  for (auto const &mesh : model->meshes) {
    EXPECT_EQ(mesh.name, "Shape");
    EXPECT_EQ(mesh.positions.size(), 3u);
    EXPECT_EQ(mesh.indices.size(), 3u);
    EXPECT_NEAR(mesh.positions[0][0], 0.f, 1e-5f);
    for (auto const &transform : mesh.transforms) {
      float const x = translation(transform, 0);
      float const y = translation(transform, 1);
      saw_origin = saw_origin || (std::abs(x) < 1e-4f && std::abs(y) < 1e-4f);
      saw_a = saw_a || (std::abs(x - 10.f) < 1e-4f && std::abs(y) < 1e-4f);
      saw_b = saw_b || (std::abs(x) < 1e-4f && std::abs(y - 5.f) < 1e-4f);
      ++transforms;
    }
  }
  EXPECT_EQ(transforms, 3u);
  EXPECT_TRUE(saw_origin);
  EXPECT_TRUE(saw_a);
  EXPECT_TRUE(saw_b);
}

TEST(UsdImport, InstanceBatchesStayWithinGraphicsLimit)
{
  fs::path const dir = fs::temp_directory_path() /
                       ("mr-importer-instances-" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(dir);
  struct Cleanup {
    fs::path dir;
    ~Cleanup()
    {
      std::error_code ec;
      fs::remove_all(dir, ec);
    }
  } cleanup{dir};
  fs::path const path = dir / "instances.usda";
  {
    std::ofstream out(path);
    ASSERT_TRUE(out.is_open());
    out << "#usda 1.0\n(\n    upAxis = \"Y\"\n)\n\n";
    out << "def Xform \"Proto\" (\n    instanceable = true\n)\n{\n";
    out << "    def Mesh \"Shape\"\n    {\n";
    out << "        int[] faceVertexCounts = [3]\n";
    out << "        int[] faceVertexIndices = [0, 1, 2]\n";
    out << "        point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]\n";
    out << "    }\n}\n\n";
    for (int i = 0; i < 11; ++i) {
      out << "def Xform \"I" << i << "\" (\n";
      out << "    instanceable = true\n";
      out << "    prepend references = </Proto>\n)\n{\n";
      out << "    double3 xformOp:translate = (" << i << ", 0, 0)\n";
      out << "    uniform token[] xformOpOrder = [\"xformOp:translate\"]\n}\n\n";
    }
  }

  auto model = mr::importer::import(path, mr::importer::Options::None);
  ASSERT_TRUE(model.has_value());
  std::size_t transforms = 0;
  for (auto const &mesh : model->meshes) {
    EXPECT_LE(mesh.transforms.size(), 10u);
    EXPECT_EQ(mesh.positions.size(), 3u);
    transforms += mesh.transforms.size();
  }
  EXPECT_EQ(transforms, 12u);
  EXPECT_GE(model->meshes.size(), 2u);
}

TEST(UsdImport, HalfPointsAndInt64Indices)
{
  auto model = mr::importer::import(data_file("wide_mesh.usda"), mr::importer::Options::LoadMeshAttributes);
  ASSERT_TRUE(model.has_value());
  auto const *mesh = find_mesh(*model, "HalfMesh");
  ASSERT_NE(mesh, nullptr);
  ASSERT_EQ(mesh->positions.size(), 3u);
  ASSERT_EQ(mesh->indices.size(), 3u);
  EXPECT_NEAR(mesh->positions[1][0], 1.f, 1e-3f);
  EXPECT_NEAR(mesh->positions[2][1], 2.f, 1e-3f);
  EXPECT_EQ(mesh->indices[0], 0u);
  EXPECT_EQ(mesh->indices[1], 1u);
  EXPECT_EQ(mesh->indices[2], 2u);
  ASSERT_EQ(mesh->attributes.size(), 3u);
  EXPECT_NEAR(mesh->attributes[0].normal[2], 1.f, 1e-3f);
  EXPECT_NEAR(mesh->attributes[2].texcoord.y(), 1.f, 1e-3f);
}
