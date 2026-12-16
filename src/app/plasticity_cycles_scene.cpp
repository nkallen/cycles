/* SPDX-License-Identifier: Apache-2.0 */
#include "app/plasticity_cycles.h"
#include "app/plasticity_cycles_internal.h"

#include "scene/background.h"
#include "scene/camera.h"
#include "scene/film.h"
#include "scene/integrator.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/pass.h"
#include "scene/shader_nodes.h"
#include "session/buffers.h"
#include "session/output_driver.h"
#include "util/colorspace.h"
#include "util/transform.h"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <limits>
#include <numbers>
#include <unordered_map>

namespace {

class ImageOutput : public ccl::OutputDriver {
 public:
  explicit ImageOutput(float *pixels) : pixels_(pixels) {}

  void write_render_tile(const Tile &tile) override
  {
    if (tile.size == tile.full_size) {
      written = tile.get_pass_pixels("combined", 4, pixels_);
    }
  }

  bool written = false;

 private:
  float *pixels_;
};

}  // namespace

const char *plasticity_cycles_add_materials(void *scene,
                                            const size_t count,
                                            const double *base_colors,
                                            const double *metallics,
                                            const double *roughnesses,
                                            int32_t *material_ids)
{
  PlasticityCyclesMaterials materials{};
  materials.base_colors = base_colors;
  materials.metallics = metallics;
  materials.roughnesses = roughnesses;
  return plasticity_cycles_add_principled_materials(scene, count, &materials, material_ids);
}

const char *plasticity_cycles_add_principled_materials(void *scene,
                                                      const size_t count,
                                                      const PlasticityCyclesMaterials *materials,
                                                      int32_t *material_ids)
{
  try {
    auto &renderer = *static_cast<PlasticityCycles *>(scene);
    auto &native_scene = *renderer.session.scene;
    const ccl::thread_scoped_lock lock(native_scene.mutex);
    renderer.materials.reserve(renderer.materials.size() + count);

    const auto &m = *materials;
    for (size_t i = 0; i < count; ++i) {
      const auto color = [i](const double *colors) {
        return ccl::make_float3(static_cast<float>(colors[3 * i]),
                                static_cast<float>(colors[3 * i + 1]),
                                static_cast<float>(colors[3 * i + 2]));
      };
      auto graph = ccl::make_unique<ccl::ShaderGraph>();
      auto *material = graph->create_node<ccl::PrincipledBsdfNode>();
      material->set_base_color(color(m.base_colors));
      material->set_metallic(static_cast<float>(m.metallics[i]));
      material->set_roughness(static_cast<float>(m.roughnesses[i]));
      if (m.iors) {
        material->set_ior(static_cast<float>(m.iors[i]));
      }
      if (m.transmissions) {
        material->set_transmission_weight(static_cast<float>(m.transmissions[i]));
      }
      if (m.clearcoats) {
        material->set_coat_weight(static_cast<float>(m.clearcoats[i]));
      }
      if (m.clearcoat_roughnesses) {
        material->set_coat_roughness(static_cast<float>(m.clearcoat_roughnesses[i]));
      }
      if (m.anisotropies) {
        material->set_anisotropic(static_cast<float>(m.anisotropies[i]));
      }
      if (m.anisotropy_rotations) {
        const double turns = m.anisotropy_rotations[i] / (2 * std::numbers::pi);
        material->set_anisotropic_rotation(static_cast<float>(turns));
      }
      if (m.opacities) {
        material->set_alpha(static_cast<float>(m.opacities[i]));
      }
      if (m.specular_intensities) {
        material->set_specular_ior_level(static_cast<float>(0.5 * m.specular_intensities[i]));
      }
      if (m.specular_colors) {
        material->set_specular_tint(color(m.specular_colors));
      }
      if (m.sheens) {
        material->set_sheen_weight(static_cast<float>(m.sheens[i]));
      }
      if (m.sheen_roughnesses) {
        material->set_sheen_roughness(static_cast<float>(m.sheen_roughnesses[i]));
      }
      if (m.sheen_colors) {
        material->set_sheen_tint(color(m.sheen_colors));
      }
      if (m.thin_film_thicknesses) {
        material->set_thin_film_thickness(static_cast<float>(m.thin_film_thicknesses[i]));
      }
      if (m.thin_film_iors) {
        material->set_thin_film_ior(static_cast<float>(m.thin_film_iors[i]));
      }
      if (m.bevel_radii && m.bevel_radii[i] > 0.0) {
        auto *bevel = graph->create_node<ccl::BevelNode>();
        bevel->set_radius(static_cast<float>(m.bevel_radii[i]));
        graph->connect(bevel->output("Normal"), material->input("Normal"));
        graph->connect(bevel->output("Normal"), material->input("Coat Normal"));
      }
      graph->connect(material->output("BSDF"), graph->output()->input("Surface"));

      auto *shader = native_scene.create_node<ccl::Shader>();
      shader->set_graph(std::move(graph));
      shader->tag_update(&native_scene);
      material_ids[i] = static_cast<int32_t>(renderer.materials.size());
      renderer.materials.push_back(shader);
    }
    return nullptr;
  }
  catch (const std::exception &error) {
    return plasticity_cycles_error(error.what());
  }
  catch (...) {
    return plasticity_cycles_error("Cycles material creation failed");
  }
}

const char *plasticity_cycles_add_meshes(void *scene,
                                        const size_t count,
                                        const float *positions,
                                        const float *normals,
                                        const uint32_t *indices,
                                        const int32_t *position_offsets,
                                        const int32_t *index_offsets,
                                        const int32_t *material_ids)
{
  try {
    auto &renderer = *static_cast<PlasticityCycles *>(scene);
    auto &native_scene = *renderer.session.scene;
    const ccl::thread_scoped_lock lock(native_scene.mutex);
    for (int i = 0; i < index_offsets[count] / 3; ++i) {
      if (material_ids[i] < 0 || static_cast<size_t>(material_ids[i]) >= renderer.materials.size()) {
        return plasticity_cycles_error("Unknown Cycles material ID");
      }
    }

    for (size_t i = 0; i < count; ++i) {
      const int position_start = position_offsets[i];
      const int index_start = index_offsets[i];
      const int vertex_count = (position_offsets[i + 1] - position_start) / 3;
      const int triangle_count = (index_offsets[i + 1] - index_start) / 3;
      auto *mesh = native_scene.create_node<ccl::Mesh>();
      mesh->resize_mesh(vertex_count, triangle_count);

      auto *mesh_positions = mesh->get_position_for_write();
      auto *mesh_normals = mesh->attributes.add(ccl::ATTR_STD_VERTEX_NORMAL)
                               ->data_for_write<ccl::packed_normal>();
      for (int vertex = 0; vertex < vertex_count; ++vertex) {
        const int start = position_start + vertex * 3;
        mesh_positions[vertex] = ccl::make_float3(
            positions[start], positions[start + 1], positions[start + 2]);
        mesh_normals[vertex] = ccl::packed_normal(
            ccl::make_float3(normals[start], normals[start + 1], normals[start + 2]));
      }

      auto &triangles = mesh->get_triangles();
      std::copy_n(indices + index_start, triangle_count * 3, triangles.data());
      std::ranges::fill(mesh->get_smooth(), true);

      ccl::array<ccl::Node *> shaders;
      std::unordered_map<int32_t, int> material_slots;
      auto &mesh_shaders = mesh->get_shader();
      for (int triangle = 0; triangle < triangle_count; ++triangle) {
        const int32_t material_id = material_ids[index_start / 3 + triangle];
        const auto [slot, inserted] = material_slots.try_emplace(
            material_id, static_cast<int>(shaders.size()));
        if (inserted) {
          auto *shader = renderer.materials[material_id];
          shader->tag_used(&native_scene);
          shaders.push_back_slow(shader);
        }
        mesh_shaders[triangle] = slot->second;
      }
      mesh->set_used_shaders(shaders);
      mesh->tag_position_modified();
      mesh->tag_triangles_modified();
      mesh->tag_smooth_modified();
      mesh->tag_shader_modified();
      mesh->tag_update(&native_scene, true);

      auto *object = native_scene.create_node<ccl::Object>();
      object->set_geometry(mesh);
      object->set_tfm(ccl::transform_identity());
      object->tag_update(&native_scene);
    }
    return nullptr;
  }
  catch (const std::exception &error) {
    return plasticity_cycles_error(error.what());
  }
  catch (...) {
    return plasticity_cycles_error("Cycles mesh creation failed");
  }
}

const char *plasticity_cycles_add_shadow_catcher(
    void *scene, const double x, const double y, const double z, const double half_size)
{
  try {
    auto &native_scene = *static_cast<PlasticityCycles *>(scene)->session.scene;
    const ccl::thread_scoped_lock lock(native_scene.mutex);
    auto *mesh = native_scene.create_node<ccl::Mesh>();
    mesh->resize_mesh(4, 2);
    const float r = static_cast<float>(half_size);
    auto *positions = mesh->get_position_for_write();
    positions[0] = ccl::make_float3(-r, -r, 0.0f);
    positions[1] = ccl::make_float3(r, -r, 0.0f);
    positions[2] = ccl::make_float3(r, r, 0.0f);
    positions[3] = ccl::make_float3(-r, r, 0.0f);
    const int triangles[] = {0, 1, 2, 0, 2, 3};
    std::ranges::copy(triangles, mesh->get_triangles().data());
    std::ranges::fill(mesh->get_smooth(), false);
    std::ranges::fill(mesh->get_shader(), 0);
    ccl::array<ccl::Node *> shaders;
    shaders.push_back_slow(native_scene.default_surface);
    mesh->set_used_shaders(shaders);
    mesh->tag_update(&native_scene, true);

    auto *object = native_scene.create_node<ccl::Object>();
    object->set_geometry(mesh);
    object->set_tfm(ccl::transform_translate(
        static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)));
    object->set_is_shadow_catcher(true);
    object->tag_update(&native_scene);
    native_scene.film->set_use_approximate_shadow_catcher(true);
    return nullptr;
  }
  catch (const std::exception &error) {
    return plasticity_cycles_error(error.what());
  }
  catch (...) {
    return plasticity_cycles_error("Cycles shadow catcher creation failed");
  }
}

const char *plasticity_cycles_set_environment(void *scene, const char *path, const double strength)
{
  return plasticity_cycles_set_hdri(scene, path, strength, 0.0, false);
}

const char *plasticity_cycles_set_hdri(void *scene,
                                       const char *path,
                                       const double strength,
                                       const double rotation,
                                       const int32_t transparent)
{
  try {
    if (!std::filesystem::is_regular_file(std::filesystem::u8path(path))) {
      return plasticity_cycles_error("Cycles environment path is not a file");
    }

    auto &native_scene = *static_cast<PlasticityCycles *>(scene)->session.scene;
    const ccl::thread_scoped_lock lock(native_scene.mutex);
    auto graph = ccl::make_unique<ccl::ShaderGraph>();
    auto *image = graph->create_node<ccl::EnvironmentTextureNode>();
    image->set_filename(ccl::ustring(path));
    image->set_colorspace(ccl::u_colorspace_auto);
    image->set_tex_mapping_rotation(ccl::make_float3(0.0f, 0.0f, static_cast<float>(rotation)));
    auto *background = graph->create_node<ccl::BackgroundNode>();
    background->set_strength(static_cast<float>(strength));
    graph->connect(image->output("Color"), background->input("Color"));
    graph->connect(background->output("Background"), graph->output()->input("Surface"));

    auto *shader = native_scene.default_background;
    shader->set_graph(std::move(graph));
    shader->tag_update(&native_scene);
    native_scene.background->set_transparent(transparent != 0);
    native_scene.background->tag_update(&native_scene);
    return nullptr;
  }
  catch (const std::exception &error) {
    return plasticity_cycles_error(error.what());
  }
  catch (...) {
    return plasticity_cycles_error("Cycles environment update failed");
  }
}

const char *plasticity_cycles_set_denoising(void *scene, const int32_t enabled)
{
  try {
    auto &native_scene = *static_cast<PlasticityCycles *>(scene)->session.scene;
    const ccl::thread_scoped_lock lock(native_scene.mutex);
    native_scene.integrator->set_use_denoise(enabled != 0);
    for (ccl::Pass *pass : native_scene.passes) {
      if (pass->get_name() == ccl::ustring("combined")) {
        pass->set_mode(enabled ? ccl::PassMode::DENOISED : ccl::PassMode::NOISY);
      }
    }
    return nullptr;
  }
  catch (const std::exception &error) {
    return plasticity_cycles_error(error.what());
  }
  catch (...) {
    return plasticity_cycles_error("Cycles denoiser update failed");
  }
}

const char *plasticity_cycles_set_camera_matrices(void *scene,
                                                  const double *view,
                                                  const double *projection)
{
  try {
    auto &native_scene = *static_cast<PlasticityCycles *>(scene)->session.scene;
    const ccl::thread_scoped_lock lock(native_scene.mutex);
    ccl::Transform camera_to_world;
    for (int row = 0; row < 3; ++row) {
      camera_to_world[row] = ccl::make_float4(static_cast<float>(view[row]),
                                              static_cast<float>(view[row + 4]),
                                              static_cast<float>(-view[row + 8]),
                                              static_cast<float>(view[row + 12]));
    }

    auto &camera = *native_scene.camera;
    camera.set_matrix(camera_to_world);
    const bool perspective = projection[15] != 1.0;
    camera.set_camera_type(perspective ? ccl::CAMERA_PERSPECTIVE : ccl::CAMERA_ORTHOGRAPHIC);
    camera.set_fov(std::numbers::pi_v<float> / 2.0f);

    const double center_x = perspective ? projection[8] : -projection[12];
    const double center_y = perspective ? projection[9] : -projection[13];
    camera.set_viewplane_left(static_cast<float>((center_x - 1.0) / projection[0]));
    camera.set_viewplane_right(static_cast<float>((center_x + 1.0) / projection[0]));
    camera.set_viewplane_bottom(static_cast<float>((center_y - 1.0) / projection[5]));
    camera.set_viewplane_top(static_cast<float>((center_y + 1.0) / projection[5]));

    if (perspective) {
      camera.set_nearclip(static_cast<float>(projection[14] / (projection[10] - 1.0)));
      camera.set_farclip(projection[10] == -1.0 ? std::numeric_limits<float>::max() :
                                                  static_cast<float>(projection[14] / (projection[10] + 1.0)));
    }
    else {
      camera.set_nearclip(static_cast<float>((projection[14] + 1.0) / projection[10]));
      camera.set_farclip(static_cast<float>((projection[14] - 1.0) / projection[10]));
    }
    return nullptr;
  }
  catch (const std::exception &error) {
    return plasticity_cycles_error(error.what());
  }
  catch (...) {
    return plasticity_cycles_error("Cycles camera update failed");
  }
}

const char *plasticity_cycles_render(void *scene,
                                     const int32_t width,
                                     const int32_t height,
                                     const int32_t samples,
                                     float *pixels)
{
  try {
    auto &session = static_cast<PlasticityCycles *>(scene)->session;
    auto &native_scene = *session.scene;
    {
      const ccl::thread_scoped_lock lock(native_scene.mutex);
      native_scene.camera->set_full_width(width);
      native_scene.camera->set_full_height(height);
    }

    ccl::BufferParams buffer;
    buffer.width = buffer.full_width = width;
    buffer.height = buffer.full_height = height;
    ccl::SessionParams params = session.params;
    params.samples = samples;
    auto driver = ccl::make_unique<ImageOutput>(pixels);
    const auto *output = driver.get();
    session.set_output_driver(std::move(driver));
    session.reset(params, buffer);
    session.start();
    session.wait();

    const bool written = output->written;
    session.set_output_driver(nullptr);
    if (session.progress.get_error()) {
      return plasticity_cycles_error(session.progress.get_error_message().c_str());
    }
    if (!written) {
      return plasticity_cycles_error("Cycles did not return an image");
    }
    return nullptr;
  }
  catch (const std::exception &error) {
    return plasticity_cycles_error(error.what());
  }
  catch (...) {
    return plasticity_cycles_error("Cycles rendering failed");
  }
}
