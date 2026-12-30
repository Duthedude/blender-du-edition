/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <cstring>

#include "scene/shader.h"
#include "kernel/svm/types.h"
#include "kernel/types.h"
#include "scene/background.h"
#include "scene/decal.h"
#include "scene/integrator.h"
#include "scene/light.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/osl.h"
#include "scene/scene.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"

#include "blender/image.h"
#include "blender/sync.h"
#include "blender/util.h"

#include "util/colorspace.h"
#include "util/log.h"
#include "util/set.h"
#include "util/string.h"
#include "util/task.h"

#include "BLI_listbase.hh"

#include "BKE_decal_projector.hh"
#include "BKE_duplilist.hh"
#include "BKE_light.h"
#include "BKE_node.hh"
#include "BKE_node_runtime.hh"
#include "BKE_world_expanse_clouds.hh"
#include "BKE_world_pbs_sun_tint.hh"

#include "NOD_shader.h"
#include "NOD_shader_nodes_inline.hh"
#include "NOD_shader_raycast.hh"

#include "DEG_depsgraph_query.hh"

#include "DNA_light_types.h"
#include "DNA_material_types.h"
#include "DNA_world_types.h"

CCL_NAMESPACE_BEGIN

using PtrInputMap = unordered_multimap<void *, ShaderInput *>;
using PtrOutputMap = map<void *, ShaderOutput *>;
using ProxyMap = map<string, ConvertNode *>;

/* Find */

void BlenderSync::find_shader(const blender::ID *id,
                              array<Node *> &used_shaders,
                              Shader *default_shader)
{
  Shader *synced_shader = (id) ? shader_map.find(id) : nullptr;
  Shader *shader = (synced_shader) ? synced_shader : default_shader;

  used_shaders.push_back_slow(shader);
  shader->tag_used(scene);
}

/* RNA translation utilities */

static VolumeSampling get_volume_sampling(blender::PointerRNA &ptr)
{
  return (VolumeSampling)get_enum(
      ptr, "volume_sampling", VOLUME_NUM_SAMPLING, VOLUME_SAMPLING_DISTANCE);
}

static VolumeInterpolation get_volume_interpolation(blender::PointerRNA &ptr)
{
  return (VolumeInterpolation)get_enum(
      ptr, "volume_interpolation", VOLUME_NUM_INTERPOLATION, VOLUME_INTERPOLATION_LINEAR);
}

static EmissionSampling get_emission_sampling(blender::PointerRNA &ptr)
{
  return (EmissionSampling)get_enum(
      ptr, "emission_sampling", EMISSION_SAMPLING_NUM, EMISSION_SAMPLING_AUTO);
}

static int validate_enum_value(const int value, const int num_values, const int default_value)
{
  if (value >= num_values) {
    return default_value;
  }
  return value;
}

static DisplacementMethod get_displacement_method(blender::Material &b_mat)
{
  const int value = b_mat.displacement_method;
  return (DisplacementMethod)validate_enum_value(value, DISPLACE_NUM_METHODS, DISPLACE_BUMP);
}

template<typename NodeType> static InterpolationType get_image_interpolation(NodeType &b_node)
{
  const int value = b_node.interpolation;
  return (InterpolationType)validate_enum_value(
      value, INTERPOLATION_NUM_TYPES, INTERPOLATION_LINEAR);
}

template<typename NodeType> static ExtensionType get_image_extension(NodeType &b_node)
{
  const int value = b_node.extension;
  return (ExtensionType)validate_enum_value(value, EXTENSION_NUM_TYPES, EXTENSION_REPEAT);
}

static ImageAlphaType get_image_alpha_type(blender::Image &b_image)
{
  const int value = b_image.alpha_mode;
  return (ImageAlphaType)validate_enum_value(value, IMAGE_ALPHA_NUM_TYPES, IMAGE_ALPHA_AUTO);
}

/* Attribute name translation utilities */

/* Since Eevee needs to know whether the attribute is uniform or varying
 * at the time it compiles the shader for the material, Blender had to
 * introduce different namespaces (types) in its attribute node. However,
 * Cycles already has object attributes that form a uniform namespace with
 * the more common varying attributes. Without completely reworking the
 * attribute handling in Cycles to introduce separate namespaces (this could
 * be especially hard for OSL which directly uses the name string), the
 * space identifier has to be added to the attribute name as a prefix.
 *
 * The prefixes include a control character to ensure the user specified
 * name can't accidentally include a special prefix.
 */

static const string_view object_attr_prefix("\x01object:");
static const string_view instancer_attr_prefix("\x01instancer:");
static const string_view view_layer_attr_prefix("\x01layer:");

static ustring blender_attribute_name_add_type(const string &name, int type)
{
  switch (type) {
    case blender::SHD_ATTRIBUTE_OBJECT:
      return ustring::concat(object_attr_prefix, name);
    case blender::SHD_ATTRIBUTE_INSTANCER:
      return ustring::concat(instancer_attr_prefix, name);
    case blender::SHD_ATTRIBUTE_VIEW_LAYER:
      return ustring::concat(view_layer_attr_prefix, name);
    default:
      return ustring(name);
  }
}

int blender_attribute_name_split_type(ustring name, string *r_real_name)
{
  const string_view sname(name);

  if (sname.substr(0, object_attr_prefix.size()) == object_attr_prefix) {
    *r_real_name = sname.substr(object_attr_prefix.size());
    return blender::SHD_ATTRIBUTE_OBJECT;
  }

  if (sname.substr(0, instancer_attr_prefix.size()) == instancer_attr_prefix) {
    *r_real_name = sname.substr(instancer_attr_prefix.size());
    return blender::SHD_ATTRIBUTE_INSTANCER;
  }

  if (sname.substr(0, view_layer_attr_prefix.size()) == view_layer_attr_prefix) {
    *r_real_name = sname.substr(view_layer_attr_prefix.size());
    return blender::SHD_ATTRIBUTE_VIEW_LAYER;
  }

  return blender::SHD_ATTRIBUTE_GEOMETRY;
}

/* Graph */

static ustring get_node_input_string(const blender::bNode &b_node, const string &name)
{
  const blender::bNodeSocket *b_sock = b_node.input_by_identifier(blender::UString(name));
  BLI_assert(b_sock->type == blender::SOCK_STRING);
  const auto &default_value = *b_sock->default_value_typed<blender::bNodeSocketValueString>();
  return ustring(default_value.value);
}

static float3 get_node_output_rgba(blender::bNode &b_node, const string &name)
{
  blender::bNodeSocket *b_sock = b_node.output_by_identifier(blender::UString(name));
  BLI_assert(b_sock->type == blender::SOCK_RGBA);
  const auto &default_value = *b_sock->default_value_typed<blender::bNodeSocketValueRGBA>();
  return make_float3(default_value.value[0], default_value.value[1], default_value.value[2]);
}

static float get_node_output_value(blender::bNode &b_node, const string &name)
{
  blender::bNodeSocket *b_sock = b_node.output_by_identifier(blender::UString(name));
  BLI_assert(b_sock->type == blender::SOCK_FLOAT);
  const auto &default_value = *b_sock->default_value_typed<blender::bNodeSocketValueFloat>();
  return default_value.value;
}

static float3 get_node_output_vector(blender::bNode &b_node, const string &name)
{
  blender::bNodeSocket *b_sock = b_node.output_by_identifier(blender::UString(name));
  BLI_assert(b_sock->type == blender::SOCK_VECTOR);
  const auto &default_value = *b_sock->default_value_typed<blender::bNodeSocketValueVector>();
  return make_float3(default_value.value[0], default_value.value[1], default_value.value[2]);
}

static SocketType::Type convert_socket_type(const blender::bNodeSocket &b_socket)
{
  switch (b_socket.type) {
    case blender::SOCK_FLOAT:
      return SocketType::FLOAT;
    case blender::SOCK_BOOLEAN:
    case blender::SOCK_INT:
      return SocketType::INT;
    case blender::SOCK_VECTOR:
      return SocketType::VECTOR;
    case blender::SOCK_RGBA:
      return SocketType::COLOR;
    case blender::SOCK_STRING:
      return SocketType::STRING;
    case blender::SOCK_SHADER:
      return SocketType::CLOSURE;

    default:
      return SocketType::UNDEFINED;
  }
}

static void set_default_value(ShaderInput *input,
                              blender::bNodeSocket &b_sock,
                              blender::Main &b_data,
                              blender::ID &b_id)
{
  Node *node = input->parent;
  const SocketType &socket = input->socket_type;

  /* copy values for non linked inputs */
  switch (input->type()) {
    case SocketType::FLOAT: {
      const auto &default_value = *b_sock.default_value_typed<blender::bNodeSocketValueFloat>();
      node->set(socket, default_value.value);
      break;
    }
    case SocketType::INT: {
      if (b_sock.type == blender::SOCK_BOOLEAN) {
        const auto &default_value =
            *b_sock.default_value_typed<blender::bNodeSocketValueBoolean>();
        /* Make sure to call the int overload of set() since this is an integer socket as far as
         * Cycles is concerned. */
        node->set(socket, default_value.value ? 1 : 0);
      }
      else {
        const auto &default_value = *b_sock.default_value_typed<blender::bNodeSocketValueInt>();
        node->set(socket, default_value.value);
      }
      break;
    }
    case SocketType::COLOR: {
      const auto &default_value = *b_sock.default_value_typed<blender::bNodeSocketValueRGBA>();
      const float *value = default_value.value;
      node->set(socket, make_float3(value[0], value[1], value[2]));
      break;
    }
    case SocketType::NORMAL:
    case SocketType::POINT:
    case SocketType::VECTOR: {
      const auto &default_value = *b_sock.default_value_typed<blender::bNodeSocketValueVector>();
      const float *value = default_value.value;
      node->set(socket, make_float3(value[0], value[1], value[2]));
      break;
    }
    case SocketType::STRING: {
      const auto &default_value = *b_sock.default_value_typed<blender::bNodeSocketValueString>();
      node->set(socket,
                (ustring)blender_absolute_path(b_data, &b_id, default_value.value).c_str());
      break;
    }
    default:
      break;
  }
}

static void get_tex_mapping(TextureNode *mapping, const blender::TexMapping *b_mapping)
{
  if (!b_mapping) {
    return;
  }

  mapping->set_tex_mapping_translation(
      make_float3(b_mapping->loc[0], b_mapping->loc[1], b_mapping->loc[2]));
  mapping->set_tex_mapping_rotation(
      make_float3(b_mapping->rot[0], b_mapping->rot[1], b_mapping->rot[2]));
  mapping->set_tex_mapping_scale(
      make_float3(b_mapping->size[0], b_mapping->size[1], b_mapping->size[2]));
  mapping->set_tex_mapping_type((TextureMapping::Type)b_mapping->type);

  mapping->set_tex_mapping_x_mapping((TextureMapping::Mapping)b_mapping->projx);
  mapping->set_tex_mapping_y_mapping((TextureMapping::Mapping)b_mapping->projy);
  mapping->set_tex_mapping_z_mapping((TextureMapping::Mapping)b_mapping->projz);
}

static bool is_image_animated(blender::eImageSource b_image_source,
                              blender::ImageUser &b_image_user)
{
  return (b_image_source == blender::IMA_SRC_MOVIE ||
          b_image_source == blender::IMA_SRC_SEQUENCE) &&
         (b_image_user.flag & blender::IMA_ANIM_ALWAYS) != 0;
}

static std::optional<RaycastNode::AttributeOutputType> raycast_get_attribute_output_type(
    const blender::eCustomDataType data_type)
{
  switch (data_type) {
    case blender::CD_PROP_FLOAT:
      return RaycastNode::ATTR_OUTPUT_FLOAT;
    case blender::CD_PROP_FLOAT3:
    case blender::CD_PROP_COLOR:
      return RaycastNode::ATTR_OUTPUT_FLOAT3;
    default:
      break;
  }
  LOG_DFATAL << "Unhandled data type " << int(data_type);
  return std::nullopt;
}

static void raycast_add_output_attribute_sockets(RaycastNode *raycast,
                                                 const blender::bNode &b_node)
{
  auto *storage = static_cast<blender::NodeShaderRaycast *>(b_node.storage);
  for (const blender::NodeRaycastSampleAttributeItem &item :
       blender::Span(storage->sample_attribute_items, storage->sample_attribute_items_num))
  {
    using blender::nodes::RaycastSampleAttributeItemsAccessor;

    const std::optional<RaycastNode::AttributeOutputType> attribute_output_type =
        raycast_get_attribute_output_type(blender::eCustomDataType(item.data_type));
    if (!attribute_output_type) {
      continue;
    }

    const string input_identifier(
        RaycastSampleAttributeItemsAccessor::input_socket_identifier_for_item(item));
    const ustring output_identifier(
        RaycastSampleAttributeItemsAccessor::output_socket_identifier_for_item(item));

    const ustring attribute_name = get_node_input_string(b_node, input_identifier);

    raycast->add_output_attribute_socket(
        attribute_name, *attribute_output_type, output_identifier);

    /* For color attributes additionally add the corresponding Alpha socket.
     * This is because colors are RGB, access to Alpha needs special handling. */
    if (item.data_type == blender::CD_PROP_COLOR) {
      const ustring alpha_output_identifier(
          RaycastSampleAttributeItemsAccessor::output_socket_identifier_for_item_alpha(item));
      raycast->add_output_attribute_socket(
          attribute_name, RaycastNode::ATTR_OUTPUT_FLOAT_ALPHA, alpha_output_identifier);
    }
  }
}

static ShaderNode *add_node(Scene *scene,
                            blender::RenderEngine &b_engine,
                            blender::Main &b_data,
                            blender::Scene &b_scene,
                            ShaderGraph *graph,
                            blender::bNodeTree &b_ntree,
                            blender::bNode &b_node)
{
  using blender::operator""_ustr;
  ShaderNode *node = nullptr;

  /* existing blender nodes */
  if (b_node.is_type("ShaderNodeRGBCurve"_ustr)) {
    const auto &mapping = *static_cast<blender::CurveMapping *>(b_node.storage);
    RGBCurvesNode *curves = graph->create_node<RGBCurvesNode>();
    array<packed_float3> curve_mapping_curves;
    float min_x;
    float max_x;
    curvemapping_color_to_array(mapping, curve_mapping_curves, RAMP_TABLE_SIZE, true);
    curvemapping_minmax(mapping, 4, &min_x, &max_x);
    curves->set_min_x(min_x);
    curves->set_max_x(max_x);
    curves->set_curves(curve_mapping_curves);
    curves->set_extrapolate((mapping.flag & blender::CUMA_EXTEND_EXTRAPOLATE) != 0);
    node = curves;
  }
  if (b_node.is_type("ShaderNodeVectorCurve"_ustr)) {
    const auto &mapping = *static_cast<blender::CurveMapping *>(b_node.storage);
    VectorCurvesNode *curves = graph->create_node<VectorCurvesNode>();
    array<packed_float3> curve_mapping_curves;
    float min_x;
    float max_x;
    curvemapping_color_to_array(mapping, curve_mapping_curves, RAMP_TABLE_SIZE, false);
    curvemapping_minmax(mapping, 3, &min_x, &max_x);
    curves->set_min_x(min_x);
    curves->set_max_x(max_x);
    curves->set_curves(curve_mapping_curves);
    curves->set_extrapolate((mapping.flag & blender::CUMA_EXTEND_EXTRAPOLATE) != 0);
    node = curves;
  }
  else if (b_node.is_type("ShaderNodeFloatCurve"_ustr)) {
    const auto &mapping = *static_cast<blender::CurveMapping *>(b_node.storage);
    FloatCurveNode *curve = graph->create_node<FloatCurveNode>();
    array<float> curve_mapping_curve;
    float min_x;
    float max_x;
    curvemapping_float_to_array(mapping, curve_mapping_curve, RAMP_TABLE_SIZE);
    curvemapping_minmax(mapping, 1, &min_x, &max_x);
    curve->set_min_x(min_x);
    curve->set_max_x(max_x);
    curve->set_curve(curve_mapping_curve);
    curve->set_extrapolate((mapping.flag & blender::CUMA_EXTEND_EXTRAPOLATE) != 0);
    node = curve;
  }
  else if (b_node.is_type("ShaderNodeValToRGB"_ustr)) {
    RGBRampNode *ramp = graph->create_node<RGBRampNode>();
    const auto &b_color_ramp = *static_cast<blender::ColorBand *>(b_node.storage);
    array<packed_float3> ramp_values;
    array<float> ramp_alpha;
    colorramp_to_array(b_color_ramp, ramp_values, ramp_alpha, RAMP_TABLE_SIZE);
    ramp->set_ramp(ramp_values);
    ramp->set_ramp_alpha(ramp_alpha);
    ramp->set_interpolate(b_color_ramp.ipotype != blender::COLBAND_INTERP_CONSTANT);
    node = ramp;
  }
  else if (b_node.is_type("ShaderNodeRGB"_ustr)) {
    ColorNode *color = graph->create_node<ColorNode>();
    color->set_value(get_node_output_rgba(b_node, "Color"));
    node = color;
  }
  else if (b_node.is_type("FunctionNodeInputVector"_ustr)) {
    ColorNode *value = graph->create_node<ColorNode>();
    const auto &storage = *static_cast<const blender::NodeInputVector *>(b_node.storage);
    value->set_value(make_float3(storage.vector[0], storage.vector[1], storage.vector[2]));
    node = value;
  }
  else if (b_node.is_type("ShaderNodeValue"_ustr)) {
    ValueNode *value = graph->create_node<ValueNode>();
    value->set_value(get_node_output_value(b_node, "Value"));
    node = value;
  }
  else if (b_node.is_type("FunctionNodeInputBool"_ustr)) {
    ValueNode *value = graph->create_node<ValueNode>();
    const auto &storage = *static_cast<const blender::NodeInputBool *>(b_node.storage);
    value->set_value(bool(storage.boolean));
    node = value;
  }
  else if (b_node.is_type("FunctionNodeInputInt"_ustr)) {
    ValueNode *value = graph->create_node<ValueNode>();
    const auto &storage = *static_cast<const blender::NodeInputInt *>(b_node.storage);
    value->set_value(storage.integer);
    node = value;
  }
  else if (b_node.is_type("ShaderNodeCameraData"_ustr)) {
    node = graph->create_node<CameraNode>();
  }
  else if (b_node.is_type("ShaderNodeInvert"_ustr)) {
    node = graph->create_node<InvertNode>();
  }
  else if (b_node.is_type("ShaderNodeGamma"_ustr)) {
    node = graph->create_node<GammaNode>();
  }
  else if (b_node.is_type("ShaderNodeBrightContrast"_ustr)) {
    node = graph->create_node<BrightContrastNode>();
  }
  else if (b_node.is_type("ShaderNodeMixRGB"_ustr)) {
    MixNode *mix = graph->create_node<MixNode>();
    mix->set_mix_type((NodeMix)b_node.custom1);
    mix->set_use_clamp(b_node.custom2 & blender::SHD_MIXRGB_CLAMP);
    node = mix;
  }
  else if (b_node.is_type("ShaderNodeMix"_ustr)) {
    const auto &storage = *static_cast<blender::NodeShaderMix *>(b_node.storage);
    if (storage.data_type == blender::SOCK_VECTOR) {
      if (storage.factor_mode == blender::NODE_MIX_MODE_UNIFORM) {
        MixVectorNode *mix_node = graph->create_node<MixVectorNode>();
        mix_node->set_use_clamp(storage.clamp_factor);
        node = mix_node;
      }
      else {
        MixVectorNonUniformNode *mix_node = graph->create_node<MixVectorNonUniformNode>();
        mix_node->set_use_clamp(storage.clamp_factor);
        node = mix_node;
      }
    }
    else if (storage.data_type == blender::SOCK_RGBA) {
      MixColorNode *mix_node = graph->create_node<MixColorNode>();
      mix_node->set_blend_type((NodeMix)storage.blend_type);
      mix_node->set_use_clamp(storage.clamp_factor);
      mix_node->set_use_clamp_result(storage.clamp_result);
      node = mix_node;
    }
    else {
      MixFloatNode *mix_node = graph->create_node<MixFloatNode>();
      mix_node->set_use_clamp(storage.clamp_factor);
      node = mix_node;
    }
  }
  else if (b_node.is_type("ShaderNodeSeparateColor"_ustr)) {
    const auto &storage = *static_cast<blender::NodeCombSepColor *>(b_node.storage);
    SeparateColorNode *separate_node = graph->create_node<SeparateColorNode>();
    separate_node->set_color_type((NodeCombSepColorType)storage.mode);
    node = separate_node;
  }
  else if (b_node.is_type("ShaderNodeCombineColor"_ustr)) {
    const auto &storage = *static_cast<blender::NodeCombSepColor *>(b_node.storage);
    CombineColorNode *combine_node = graph->create_node<CombineColorNode>();
    combine_node->set_color_type((NodeCombSepColorType)storage.mode);
    node = combine_node;
  }
  else if (b_node.is_type("ShaderNodeSeparateXYZ"_ustr)) {
    node = graph->create_node<SeparateXYZNode>();
  }
  else if (b_node.is_type("FunctionNodeGetVectorComponent"_ustr)) {
    node = graph->create_node<GetVectorComponentNode>();
  }
  else if (b_node.is_type("ShaderNodeCombineXYZ"_ustr)) {
    node = graph->create_node<CombineXYZNode>();
  }
  else if (b_node.is_type("ShaderNodeHueSaturation"_ustr)) {
    node = graph->create_node<HSVNode>();
  }
  else if (b_node.is_type("ShaderNodeRGBToBW"_ustr)) {
    node = graph->create_node<RGBToBWNode>();
  }
  else if (b_node.is_type("ShaderNodeMapRange"_ustr)) {
    const auto &storage = *static_cast<blender::NodeMapRange *>(b_node.storage);
    if (storage.data_type == blender::CD_PROP_FLOAT3) {
      VectorMapRangeNode *vector_map_range_node = graph->create_node<VectorMapRangeNode>();
      vector_map_range_node->set_use_clamp(storage.clamp);
      vector_map_range_node->set_range_type((NodeMapRangeType)storage.interpolation_type);
      node = vector_map_range_node;
    }
    else {
      MapRangeNode *map_range_node = graph->create_node<MapRangeNode>();
      map_range_node->set_clamp(storage.clamp);
      map_range_node->set_range_type((NodeMapRangeType)storage.interpolation_type);
      node = map_range_node;
    }
  }
  else if (b_node.is_type("ShaderNodeClamp"_ustr)) {
    ClampNode *clamp_node = graph->create_node<ClampNode>();
    clamp_node->set_clamp_type((NodeClampType)b_node.custom1);
    node = clamp_node;
  }
  else if (b_node.is_type("ShaderNodeMath"_ustr)) {
    MathNode *math_node = graph->create_node<MathNode>();
    math_node->set_math_type((NodeMathType)b_node.custom1);
    math_node->set_use_clamp(b_node.custom2);
    node = math_node;
  }
  else if (b_node.is_type("FunctionNodeBooleanMath"_ustr)) {
    BooleanMathNode *boolean_math_node = graph->create_node<BooleanMathNode>();
    boolean_math_node->set_math_type((NodeBooleanMathType)b_node.custom1);
    node = boolean_math_node;
  }
  else if (b_node.is_type("FunctionNodeIntegerMath"_ustr)) {
    IntegerMathNode *integer_math_node = graph->create_node<IntegerMathNode>();
    integer_math_node->set_math_type((NodeIntegerMathType)b_node.custom1);
    node = integer_math_node;
  }
  else if (b_node.is_type("ShaderNodeVectorMath"_ustr)) {
    VectorMathNode *vector_math_node = graph->create_node<VectorMathNode>();
    vector_math_node->set_math_type((NodeVectorMathType)b_node.custom1);
    node = vector_math_node;
  }
  else if (b_node.is_type("ShaderNodeVectorRotate"_ustr)) {
    VectorRotateNode *vector_rotate_node = graph->create_node<VectorRotateNode>();
    vector_rotate_node->set_rotate_type((NodeVectorRotateType)b_node.custom1);
    vector_rotate_node->set_invert(b_node.custom2);
    node = vector_rotate_node;
  }
  else if (b_node.is_type("ShaderNodeVectorTransform"_ustr)) {
    const auto &storage = *static_cast<blender::NodeShaderVectTransform *>(b_node.storage);
    VectorTransformNode *vtransform = graph->create_node<VectorTransformNode>();
    vtransform->set_transform_type((NodeVectorTransformType)storage.type);
    vtransform->set_convert_from((NodeVectorTransformConvertSpace)storage.convert_from);
    vtransform->set_convert_to((NodeVectorTransformConvertSpace)storage.convert_to);
    node = vtransform;
  }
  else if (b_node.is_type("ShaderNodeNormal"_ustr)) {
    NormalNode *norm = graph->create_node<NormalNode>();
    norm->set_direction(get_node_output_vector(b_node, "Normal"));
    node = norm;
  }
  else if (b_node.is_type("ShaderNodeMapping"_ustr)) {
    MappingNode *mapping = graph->create_node<MappingNode>();
    mapping->set_mapping_type((NodeMappingType)b_node.custom1);
    node = mapping;
  }
  else if (b_node.is_type("ShaderNodeFresnel"_ustr)) {
    node = graph->create_node<FresnelNode>();
  }
  else if (b_node.is_type("ShaderNodeLayerWeight"_ustr)) {
    node = graph->create_node<LayerWeightNode>();
  }
  else if (b_node.is_type("ShaderNodeAddShader"_ustr)) {
    node = graph->create_node<AddClosureNode>();
  }
  else if (b_node.is_type("ShaderNodeMixShader"_ustr)) {
    node = graph->create_node<MixClosureNode>();
  }
  else if (b_node.is_type("ShaderNodeAttribute"_ustr)) {
    const auto &storage = *static_cast<blender::NodeShaderAttribute *>(b_node.storage);
    AttributeNode *attr = graph->create_node<AttributeNode>();
    attr->set_attribute(blender_attribute_name_add_type(storage.name, storage.type));
    node = attr;
  }
  else if (b_node.is_type("ShaderNodeBackground"_ustr)) {
    node = graph->create_node<BackgroundNode>();
  }
  else if (b_node.is_type("ShaderNodeHoldout"_ustr)) {
    node = graph->create_node<HoldoutNode>();
  }
  else if (b_node.is_type("ShaderNodeBsdfDiffuse"_ustr)) {
    node = graph->create_node<DiffuseBsdfNode>();
  }
  else if (b_node.is_type("ShaderNodeSubsurfaceScattering"_ustr)) {
    SubsurfaceScatteringNode *subsurface = graph->create_node<SubsurfaceScatteringNode>();

    switch (b_node.custom1) {
      case blender::SHD_SUBSURFACE_BURLEY:
        subsurface->set_method(CLOSURE_BSSRDF_BURLEY_ID);
        break;
      case blender::SHD_SUBSURFACE_RANDOM_WALK:
        subsurface->set_method(CLOSURE_BSSRDF_RANDOM_WALK_ID);
        break;
      case blender::SHD_SUBSURFACE_RANDOM_WALK_SKIN:
        subsurface->set_method(CLOSURE_BSSRDF_RANDOM_WALK_SKIN_ID);
        break;
      case blender::SHD_SUBSURFACE_RANDOM_WALK_LEGACY:
        subsurface->set_method(CLOSURE_BSSRDF_RANDOM_WALK_LEGACY_ID);
        break;
    }

    node = subsurface;
  }
  else if (b_node.is_type("ShaderNodeBsdfMetallic"_ustr)) {
    MetallicBsdfNode *metal = graph->create_node<MetallicBsdfNode>();

    switch (b_node.custom1) {
      case blender::SHD_GLOSSY_BECKMANN:
        metal->set_distribution(CLOSURE_BSDF_MICROFACET_BECKMANN_ID);
        break;
      case blender::SHD_GLOSSY_GGX:
        metal->set_distribution(CLOSURE_BSDF_MICROFACET_GGX_ID);
        break;
      case blender::SHD_GLOSSY_MULTI_GGX:
        metal->set_distribution(CLOSURE_BSDF_MICROFACET_MULTI_GGX_ID);
        break;
    }

    switch (b_node.custom2) {
      case blender::SHD_PHYSICAL_CONDUCTOR:
        metal->set_fresnel_type(CLOSURE_BSDF_PHYSICAL_CONDUCTOR);
        break;
      case blender::SHD_CONDUCTOR_F82:
        metal->set_fresnel_type(CLOSURE_BSDF_F82_CONDUCTOR);
        break;
    }
    node = metal;
  }
  else if (b_node.is_type("ShaderNodeBsdfAnisotropic"_ustr)) {
    GlossyBsdfNode *glossy = graph->create_node<GlossyBsdfNode>();

    switch (b_node.custom1) {
      case blender::SHD_GLOSSY_BECKMANN:
        glossy->set_distribution(CLOSURE_BSDF_MICROFACET_BECKMANN_ID);
        break;
      case blender::SHD_GLOSSY_GGX:
        glossy->set_distribution(CLOSURE_BSDF_MICROFACET_GGX_ID);
        break;
      case blender::SHD_GLOSSY_ASHIKHMIN_SHIRLEY:
        glossy->set_distribution(CLOSURE_BSDF_ASHIKHMIN_SHIRLEY_ID);
        break;
      case blender::SHD_GLOSSY_MULTI_GGX:
        glossy->set_distribution(CLOSURE_BSDF_MICROFACET_MULTI_GGX_ID);
        break;
    }
    node = glossy;
  }
  else if (b_node.is_type("ShaderNodeBsdfGlass"_ustr)) {
    GlassBsdfNode *glass = graph->create_node<GlassBsdfNode>();
    switch (b_node.custom1) {
      case blender::SHD_GLOSSY_BECKMANN:
        glass->set_distribution(CLOSURE_BSDF_MICROFACET_BECKMANN_GLASS_ID);
        break;
      case blender::SHD_GLOSSY_GGX:
        glass->set_distribution(CLOSURE_BSDF_MICROFACET_GGX_GLASS_ID);
        break;
      case blender::SHD_GLOSSY_MULTI_GGX:
        glass->set_distribution(CLOSURE_BSDF_MICROFACET_MULTI_GGX_GLASS_ID);
        break;
    }
    node = glass;
  }
  else if (b_node.is_type("ShaderNodeBsdfRefraction"_ustr)) {
    RefractionBsdfNode *refraction = graph->create_node<RefractionBsdfNode>();
    switch (b_node.custom1) {
      case blender::SHD_GLOSSY_BECKMANN:
        refraction->set_distribution(CLOSURE_BSDF_MICROFACET_BECKMANN_REFRACTION_ID);
        break;
      case blender::SHD_GLOSSY_GGX:
        refraction->set_distribution(CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID);
        break;
    }
    node = refraction;
  }
  else if (b_node.is_type("ShaderNodeBsdfToon"_ustr)) {
    ToonBsdfNode *toon = graph->create_node<ToonBsdfNode>();
    switch (b_node.custom1) {
      case blender::SHD_TOON_DIFFUSE:
        toon->set_component(CLOSURE_BSDF_DIFFUSE_TOON_ID);
        break;
      case blender::SHD_TOON_GLOSSY:
        toon->set_component(CLOSURE_BSDF_GLOSSY_TOON_ID);
        break;
    }
    node = toon;
  }
  else if (b_node.is_type("ShaderNodeBsdfHair"_ustr)) {
    HairBsdfNode *hair = graph->create_node<HairBsdfNode>();
    switch (b_node.custom1) {
      case blender::SHD_HAIR_REFLECTION:
        hair->set_component(CLOSURE_BSDF_HAIR_REFLECTION_ID);
        break;
      case blender::SHD_HAIR_TRANSMISSION:
        hair->set_component(CLOSURE_BSDF_HAIR_TRANSMISSION_ID);
        break;
    }
    node = hair;
  }
  else if (b_node.is_type("ShaderNodeBsdfHairPrincipled"_ustr)) {
    const auto &storage = *static_cast<blender::NodeShaderHairPrincipled *>(b_node.storage);
    PrincipledHairBsdfNode *principled_hair = graph->create_node<PrincipledHairBsdfNode>();
    principled_hair->set_model((NodePrincipledHairModel)validate_enum_value(
        storage.model, NODE_PRINCIPLED_HAIR_MODEL_NUM, NODE_PRINCIPLED_HAIR_HUANG));
    principled_hair->set_parametrization((NodePrincipledHairParametrization)validate_enum_value(
        storage.parametrization,
        NODE_PRINCIPLED_HAIR_PARAMETRIZATION_NUM,
        NODE_PRINCIPLED_HAIR_REFLECTANCE));
    node = principled_hair;
  }
  else if (b_node.is_type("ShaderNodeBsdfPrincipled"_ustr)) {
    PrincipledBsdfNode *principled = graph->create_node<PrincipledBsdfNode>();
    switch (b_node.custom1) {
      case blender::SHD_GLOSSY_GGX:
        principled->set_distribution(CLOSURE_BSDF_MICROFACET_GGX_GLASS_ID);
        break;
      case blender::SHD_GLOSSY_MULTI_GGX:
        principled->set_distribution(CLOSURE_BSDF_MICROFACET_MULTI_GGX_GLASS_ID);
        break;
    }
    switch (b_node.custom2) {
      case blender::SHD_SUBSURFACE_BURLEY:
        principled->set_subsurface_method(CLOSURE_BSSRDF_BURLEY_ID);
        break;
      case blender::SHD_SUBSURFACE_RANDOM_WALK:
        principled->set_subsurface_method(CLOSURE_BSSRDF_RANDOM_WALK_ID);
        break;
      case blender::SHD_SUBSURFACE_RANDOM_WALK_SKIN:
        principled->set_subsurface_method(CLOSURE_BSSRDF_RANDOM_WALK_SKIN_ID);
        break;
      case blender::SHD_SUBSURFACE_RANDOM_WALK_LEGACY:
        principled->set_subsurface_method(CLOSURE_BSSRDF_RANDOM_WALK_LEGACY_ID);
        break;
    }
    node = principled;
  }
  else if (b_node.is_type("ShaderNodeBsdfTranslucent"_ustr)) {
    node = graph->create_node<TranslucentBsdfNode>();
  }
  else if (b_node.is_type("ShaderNodeBsdfTransparent"_ustr)) {
    node = graph->create_node<TransparentBsdfNode>();
  }
  else if (b_node.is_type("ShaderNodeBsdfRayPortal"_ustr)) {
    node = graph->create_node<RayPortalBsdfNode>();
  }
  else if (b_node.is_type("ShaderNodeBsdfSheen"_ustr)) {
    SheenBsdfNode *sheen = graph->create_node<SheenBsdfNode>();
    switch (b_node.custom1) {
      case SHD_SHEEN_ASHIKHMIN:
        sheen->set_distribution(CLOSURE_BSDF_ASHIKHMIN_VELVET_ID);
        break;
      case SHD_SHEEN_MICROFIBER:
        sheen->set_distribution(CLOSURE_BSDF_SHEEN_ID);
        break;
    }
    node = sheen;
  }
  else if (b_node.is_type("ShaderNodeEmission"_ustr)) {
    node = graph->create_node<EmissionNode>();
  }
  else if (b_node.is_type("ShaderNodeAmbientOcclusion"_ustr)) {
    AmbientOcclusionNode *ao = graph->create_node<AmbientOcclusionNode>();
    ao->set_samples(b_node.custom1);
    ao->set_inside(b_node.custom2 & blender::SHD_AO_INSIDE);
    ao->set_only_local(b_node.custom2 & blender::SHD_AO_LOCAL);
    node = ao;
  }
  else if (b_node.is_type("ShaderNodeVolumeScatter"_ustr)) {
    ScatterVolumeNode *scatter = graph->create_node<ScatterVolumeNode>();
    switch (b_node.custom1) {
      case blender::SHD_PHASE_HENYEY_GREENSTEIN:
        scatter->set_phase(CLOSURE_VOLUME_HENYEY_GREENSTEIN_ID);
        break;
      case blender::SHD_PHASE_FOURNIER_FORAND:
        scatter->set_phase(CLOSURE_VOLUME_FOURNIER_FORAND_ID);
        break;
      case blender::SHD_PHASE_DRAINE:
        scatter->set_phase(CLOSURE_VOLUME_DRAINE_ID);
        break;
      case blender::SHD_PHASE_RAYLEIGH:
        scatter->set_phase(CLOSURE_VOLUME_RAYLEIGH_ID);
        break;
      case blender::SHD_PHASE_MIE:
        scatter->set_phase(CLOSURE_VOLUME_MIE_ID);
        break;
    }
    node = scatter;
  }
  else if (b_node.is_type("ShaderNodeVolumeAbsorption"_ustr)) {
    node = graph->create_node<AbsorptionVolumeNode>();
  }
  else if (b_node.is_type("ShaderNodeVolumeCoefficients"_ustr)) {
    VolumeCoefficientsNode *coeffs = graph->create_node<VolumeCoefficientsNode>();
    switch (b_node.custom1) {
      case blender::SHD_PHASE_HENYEY_GREENSTEIN:
        coeffs->set_phase(CLOSURE_VOLUME_HENYEY_GREENSTEIN_ID);
        break;
      case blender::SHD_PHASE_FOURNIER_FORAND:
        coeffs->set_phase(CLOSURE_VOLUME_FOURNIER_FORAND_ID);
        break;
      case blender::SHD_PHASE_DRAINE:
        coeffs->set_phase(CLOSURE_VOLUME_DRAINE_ID);
        break;
      case blender::SHD_PHASE_RAYLEIGH:
        coeffs->set_phase(CLOSURE_VOLUME_RAYLEIGH_ID);
        break;
      case blender::SHD_PHASE_MIE:
        coeffs->set_phase(CLOSURE_VOLUME_MIE_ID);
        break;
    }
    node = coeffs;
  }
  else if (b_node.is_type("ShaderNodeVolumePrincipled"_ustr)) {
    PrincipledVolumeNode *principled = graph->create_node<PrincipledVolumeNode>();
    node = principled;
  }
  else if (b_node.is_type("ShaderNodeNewGeometry"_ustr)) {
    node = graph->create_node<GeometryNode>();
  }
  else if (b_node.is_type("ShaderNodeWireframe"_ustr)) {
    WireframeNode *wire = graph->create_node<WireframeNode>();
    wire->set_use_pixel_size(b_node.custom1);
    node = wire;
  }
  else if (b_node.is_type("ShaderNodeWavelength"_ustr)) {
    node = graph->create_node<WavelengthNode>();
  }
  else if (b_node.is_type("ShaderNodeBlackbody"_ustr)) {
    node = graph->create_node<BlackbodyNode>();
  }
  else if (b_node.is_type("ShaderNodeLightPath"_ustr)) {
    node = graph->create_node<LightPathNode>();
  }
  else if (b_node.is_type("ShaderNodeLightFalloff"_ustr)) {
    node = graph->create_node<LightFalloffNode>();
  }
  else if (b_node.is_type("ShaderNodeObjectInfo"_ustr)) {
    node = graph->create_node<ObjectInfoNode>();
  }
  else if (b_node.is_type("ShaderNodeParticleInfo"_ustr)) {
    node = graph->create_node<ParticleInfoNode>();
  }
  else if (b_node.is_type("ShaderNodeHairInfo"_ustr)) {
    node = graph->create_node<HairInfoNode>();
  }
  else if (b_node.is_type("ShaderNodePointInfo"_ustr)) {
    node = graph->create_node<PointInfoNode>();
  }
  else if (b_node.is_type("ShaderNodeVolumeInfo"_ustr)) {
    node = graph->create_node<VolumeInfoNode>();
  }
  else if (b_node.is_type("ShaderNodeVertexColor"_ustr)) {
    const auto &storage = *static_cast<blender::NodeShaderVertexColor *>(b_node.storage);
    VertexColorNode *vertex_color_node = graph->create_node<VertexColorNode>();
    vertex_color_node->set_layer_name(ustring(storage.layer_name));
    node = vertex_color_node;
  }
  else if (b_node.is_type("ShaderNodeBump"_ustr)) {
    BumpNode *bump = graph->create_node<BumpNode>();
    bump->set_invert(b_node.custom1);
    node = bump;
  }
  else if (b_node.is_type("ShaderNodeScript"_ustr)) {
#ifdef WITH_OSL
    const auto &storage = *static_cast<blender::NodeShaderScript *>(b_node.storage);
    if (scene->shader_manager->use_osl()) {
      const string bytecode_hash = storage.bytecode_hash;
      if (!bytecode_hash.empty()) {
        node = OSLShaderManager::osl_node(graph, scene, "", bytecode_hash, storage.bytecode);
      }
      else {
        const string absolute_filepath = blender_absolute_path(
            b_data, &b_ntree.id, storage.filepath);
        node = OSLShaderManager::osl_node(graph, scene, absolute_filepath, "");
      }
    }
#else
    (void)b_data;
    (void)b_ntree;
#endif
  }
  else if (b_node.is_type("ShaderNodeTexImage"_ustr)) {
    const auto &storage = *static_cast<blender::NodeTexImage *>(b_node.storage);
    blender::Image *b_image = blender::id_cast<blender::Image *>(b_node.id);
    blender::ImageUser &b_image_user = const_cast<blender::ImageUser &>(storage.iuser);
    ImageTextureNode *image = graph->create_node<ImageTextureNode>();

    image->set_interpolation(get_image_interpolation(storage));
    image->set_extension(get_image_extension(storage));
    image->set_projection((NodeImageProjection)storage.projection);
    image->set_projection_blend(storage.projection_blend);
    const blender::TexMapping &b_texture_mapping = storage.base.tex_mapping;
    get_tex_mapping(image, &b_texture_mapping);

    if (b_image) {
      const blender::eImageSource b_image_source = blender::eImageSource(b_image->source);
      blender::PointerRNA image_rna_ptr = RNA_id_pointer_create(&b_image->id);
      image->set_colorspace(ustring(b_image->colorspace_settings.name));
      image->set_animated(is_image_animated(b_image_source, b_image_user));
      image->set_alpha_type(get_image_alpha_type(*b_image));

      if (b_image_source == blender::IMA_SRC_TILED) {
        array<int> tiles;
        for (blender::ImageTile &b_tile : b_image->tiles) {
          tiles.push_back_slow(b_tile.tile_number);
        }
        image->set_tiles(tiles);
      }

      /* builtin images will use callback-based reading because
       * they could only be loaded correct from blender side
       */
      const bool is_builtin = image_is_builtin(*b_image, b_engine);

      if (is_builtin) {
        /* for builtin images we're using image datablock name to find an image to
         * read pixels from later
         *
         * also store frame number as well, so there's no differences in handling
         * builtin names for packed images and movies
         */
        const int scene_frame = b_scene.r.cfra;
        const int image_frame = image_user_frame_number(b_image_user, *b_image, scene_frame);
        if (b_image_source != blender::IMA_SRC_TILED) {
          image->handle = scene->image_manager->add_image(
              make_unique<BlenderImageLoader>(b_image,
                                              &b_image_user,
                                              image_frame,
                                              0,
                                              (b_engine.flag & blender::RE_ENGINE_PREVIEW) != 0),
              image->image_params());
        }
        else {
          vector<unique_ptr<ImageLoader>> loaders;
          loaders.reserve(image->get_tiles().size());
          for (const int tile_number : image->get_tiles()) {
            loaders.push_back(make_unique<BlenderImageLoader>(
                b_image,
                &b_image_user,
                image_frame,
                tile_number,
                (b_engine.flag & blender::RE_ENGINE_PREVIEW) != 0));
          }

          image->handle = scene->image_manager->add_image(std::move(loaders),
                                                          image->image_params());
        }
      }
      else {
        const ustring filename = ustring(
            image_user_file_path(b_data, b_image_user, *b_image, b_scene.r.cfra));
        image->set_filename(filename);
      }
    }
    node = image;
  }
  else if (b_node.is_type("ShaderNodeTexEnvironment"_ustr)) {
    const auto &storage = *static_cast<blender::NodeTexEnvironment *>(b_node.storage);
    blender::Image *b_image = blender::id_cast<blender::Image *>(b_node.id);
    blender::ImageUser &b_image_user = const_cast<blender::ImageUser &>(storage.iuser);
    EnvironmentTextureNode *env = graph->create_node<EnvironmentTextureNode>();

    env->set_interpolation(get_image_interpolation(storage));
    env->set_projection((NodeEnvironmentProjection)storage.projection);
    const blender::TexMapping &b_texture_mapping = storage.base.tex_mapping;
    get_tex_mapping(env, &b_texture_mapping);

    if (b_image) {
      const blender::eImageSource b_image_source = blender::eImageSource(b_image->source);
      blender::PointerRNA image_rna_ptr = RNA_id_pointer_create(&b_image->id);
      env->set_colorspace(ustring(b_image->colorspace_settings.name));
      env->set_animated(is_image_animated(b_image_source, b_image_user));
      env->set_alpha_type(get_image_alpha_type(*b_image));

      const bool is_builtin = image_is_builtin(*b_image, b_engine);

      if (is_builtin) {
        const int scene_frame = b_scene.r.cfra;
        const int image_frame = image_user_frame_number(b_image_user, *b_image, scene_frame);
        env->handle = scene->image_manager->add_image(
            make_unique<BlenderImageLoader>(b_image,
                                            &b_image_user,
                                            image_frame,
                                            0,
                                            (b_engine.flag & blender::RE_ENGINE_PREVIEW) != 0),
            env->image_params());
      }
      else {
        env->set_filename(
            ustring(image_user_file_path(b_data, b_image_user, *b_image, b_scene.r.cfra)));
      }
    }
    node = env;
  }
  else if (b_node.is_type("ShaderNodeTexGradient"_ustr)) {
    const auto &storage = *static_cast<blender::NodeTexGradient *>(b_node.storage);
    GradientTextureNode *gradient = graph->create_node<GradientTextureNode>();
    gradient->set_gradient_type((NodeGradientType)storage.gradient_type);
    const blender::TexMapping &b_texture_mapping = storage.base.tex_mapping;
    get_tex_mapping(gradient, &b_texture_mapping);
    node = gradient;
  }
  else if (b_node.is_type("ShaderNodeTexVoronoi"_ustr)) {
    const auto &storage = *static_cast<blender::NodeTexVoronoi *>(b_node.storage);
    VoronoiTextureNode *voronoi = graph->create_node<VoronoiTextureNode>();
    voronoi->set_dimensions(storage.dimensions);
    voronoi->set_feature((NodeVoronoiFeature)storage.feature);
    voronoi->set_metric((NodeVoronoiDistanceMetric)storage.distance);
    voronoi->set_use_normalize(storage.normalize);
    const blender::TexMapping &b_texture_mapping = storage.base.tex_mapping;
    get_tex_mapping(voronoi, &b_texture_mapping);
    node = voronoi;
  }
  else if (b_node.is_type("ShaderNodeTexMagic"_ustr)) {
    const auto &storage = *static_cast<blender::NodeTexMagic *>(b_node.storage);
    MagicTextureNode *magic = graph->create_node<MagicTextureNode>();
    magic->set_depth(storage.depth);
    const blender::TexMapping &b_texture_mapping = storage.base.tex_mapping;
    get_tex_mapping(magic, &b_texture_mapping);
    node = magic;
  }
  else if (b_node.is_type("ShaderNodeTexWave"_ustr)) {
    const auto &storage = *static_cast<blender::NodeTexWave *>(b_node.storage);
    WaveTextureNode *wave = graph->create_node<WaveTextureNode>();
    wave->set_wave_type((NodeWaveType)storage.wave_type);
    wave->set_bands_direction((NodeWaveBandsDirection)storage.bands_direction);
    wave->set_rings_direction((NodeWaveRingsDirection)storage.rings_direction);
    wave->set_profile((NodeWaveProfile)storage.wave_profile);
    const blender::TexMapping &b_texture_mapping = storage.base.tex_mapping;
    get_tex_mapping(wave, &b_texture_mapping);
    node = wave;
  }
  else if (b_node.is_type("ShaderNodeTexChecker"_ustr)) {
    const auto &storage = *static_cast<blender::NodeTexChecker *>(b_node.storage);
    CheckerTextureNode *checker = graph->create_node<CheckerTextureNode>();
    const blender::TexMapping &b_texture_mapping = storage.base.tex_mapping;
    get_tex_mapping(checker, &b_texture_mapping);
    node = checker;
  }
  else if (b_node.is_type("ShaderNodeTexBrick"_ustr)) {
    const auto &storage = *static_cast<blender::NodeTexBrick *>(b_node.storage);
    BrickTextureNode *brick = graph->create_node<BrickTextureNode>();
    brick->set_offset(storage.offset);
    brick->set_offset_frequency(storage.offset_freq);
    brick->set_squash(storage.squash);
    brick->set_squash_frequency(storage.squash_freq);
    const blender::TexMapping &b_texture_mapping = storage.base.tex_mapping;
    get_tex_mapping(brick, &b_texture_mapping);
    node = brick;
  }
  else if (b_node.is_type("ShaderNodeTexNoise"_ustr)) {
    const auto &storage = *static_cast<blender::NodeTexNoise *>(b_node.storage);
    NoiseTextureNode *noise = graph->create_node<NoiseTextureNode>();
    noise->set_dimensions(storage.dimensions);
    noise->set_type((NodeNoiseType)storage.type);
    noise->set_use_normalize(storage.normalize);
    const blender::TexMapping &b_texture_mapping = storage.base.tex_mapping;
    get_tex_mapping(noise, &b_texture_mapping);
    node = noise;
  }
  else if (b_node.is_type("ShaderNodeTexGabor"_ustr)) {
    const auto &storage = *static_cast<blender::NodeTexGabor *>(b_node.storage);
    GaborTextureNode *gabor = graph->create_node<GaborTextureNode>();
    gabor->set_type((NodeGaborType)storage.type);
    const blender::TexMapping &b_texture_mapping = storage.base.tex_mapping;
    get_tex_mapping(gabor, &b_texture_mapping);
    node = gabor;
  }
  else if (b_node.is_type("ShaderNodeTexCoord"_ustr)) {
    TextureCoordinateNode *tex_coord = graph->create_node<TextureCoordinateNode>();
    tex_coord->set_from_dupli(b_node.custom1);
    if (const blender::ID *b_object = b_node.id) {
      tex_coord->set_use_transform(true);
      tex_coord->set_ob_tfm(
          get_transform(blender::id_cast<const blender::Object *>(b_object)->object_to_world()));
    }
    node = tex_coord;
  }
  else if (b_node.is_type("ShaderNodeTexSky"_ustr)) {
    const auto &storage = *static_cast<blender::NodeTexSky *>(b_node.storage);
    SkyTextureNode *sky = graph->create_node<SkyTextureNode>();
    sky->set_sky_type((NodeSkyType)storage.sky_model);
    sky->set_sun_direction(normalize(make_float3(
        storage.sun_direction[0], storage.sun_direction[1], storage.sun_direction[2])));
    sky->set_turbidity(storage.turbidity);
    sky->set_ground_albedo(storage.ground_albedo);
    sky->set_sun_disc(storage.sun_disc);
    sky->set_sun_size(storage.sun_size);
    sky->set_sun_intensity(storage.sun_intensity);
    sky->set_sun_elevation(storage.sun_elevation);
    sky->set_sun_rotation(storage.sun_rotation);
    sky->set_altitude(storage.altitude);
    sky->set_air_density(storage.air_density);
    sky->set_aerosol_density(storage.aerosol_density);
    sky->set_ozone_density(storage.ozone_density);
    const blender::TexMapping &b_texture_mapping = storage.base.tex_mapping;
    get_tex_mapping(sky, &b_texture_mapping);
    node = sky;
  }
  else if (b_node.is_type("ShaderNodeTexIES"_ustr)) {
    const auto &storage = *static_cast<blender::NodeShaderTexIES *>(b_node.storage);
    IESLightNode *ies = graph->create_node<IESLightNode>();
    switch (storage.mode) {
      case blender::NODE_IES_EXTERNAL:
        ies->set_filename(ustring(blender_absolute_path(b_data, &b_ntree.id, storage.filepath)));
        break;
      case blender::NODE_IES_INTERNAL:
        ustring ies_content = ustring(get_text_datablock_content(b_node.id));
        ies->set_ies(ies_content);
        break;
    }
    node = ies;
  }
  else if (b_node.is_type("ShaderNodeTexWhiteNoise"_ustr)) {
    WhiteNoiseTextureNode *white_noise_node = graph->create_node<WhiteNoiseTextureNode>();
    white_noise_node->set_dimensions(b_node.custom1);
    node = white_noise_node;
  }
  else if (b_node.is_type("ShaderNodeNormalMap"_ustr)) {
    const auto &storage = *static_cast<blender::NodeShaderNormalMap *>(b_node.storage);
    NormalMapNode *nmap = graph->create_node<NormalMapNode>();
    nmap->set_space(NodeNormalMapSpace(storage.space));
    nmap->set_attribute(ustring(storage.uv_map));
    nmap->set_convention(NodeNormalMapConvention(storage.convention));
    nmap->set_base(NodeNormalMapBase(storage.base));
    node = nmap;
  }
  else if (b_node.is_type("ShaderNodeRadialTiling"_ustr)) {
    const auto &storage = *static_cast<blender::NodeRadialTiling *>(b_node.storage);
    RadialTilingNode *radial_tiling = graph->create_node<RadialTilingNode>();
    radial_tiling->set_use_normalize(storage.normalize);
    node = radial_tiling;
  }
  else if (b_node.is_type("ShaderNodeTriplanar"_ustr)) {
    const auto &storage = *static_cast<blender::NodeShaderTriplanar *>(b_node.storage);
    TriplanarNode *tri = graph->create_node<TriplanarNode>();
    tri->set_space(int(storage.space));
    tri->set_projection(int(storage.projection));
    tri->set_sample_mode(int(storage.sample_mode));
    tri->set_normal_blend(int(storage.normal_blend));
    tri->set_anti_tile(storage.anti_tile != 0);

    blender::Image *b_height_ima = blender::id_cast<blender::Image *>(b_node.id);
    if (b_height_ima != nullptr) {
      ImageParams h_params;
      h_params.colorspace = ustring(b_height_ima->colorspace_settings.name);
      h_params.alpha_type = IMAGE_ALPHA_IGNORE;
      h_params.interpolation = INTERPOLATION_LINEAR;
      h_params.extension = EXTENSION_REPEAT;
      const bool is_builtin = image_is_builtin(*b_height_ima, b_engine);
      if (is_builtin) {
        blender::ImageUser h_iuser{};
        BKE_imageuser_default(&h_iuser);
        tri->height_handle = scene->image_manager->add_image(
            make_unique<BlenderImageLoader>(b_height_ima,
                                            &h_iuser,
                                            b_scene.r.cfra,
                                            0,
                                            (b_engine.flag & blender::RE_ENGINE_PREVIEW) != 0),
            h_params);
      }
      else {
        blender::ImageUser h_iuser{};
        BKE_imageuser_default(&h_iuser);
        const string filepath = image_user_file_path(b_data, h_iuser, *b_height_ima, b_scene.r.cfra);
        tri->set_height_filename(ustring(filepath));
        if (!filepath.empty()) {
          tri->height_handle = scene->image_manager->add_image(filepath, h_params);
        }
        else {
          tri->height_handle = scene->image_manager->add_image(
              make_unique<BlenderImageLoader>(b_height_ima,
                                              &h_iuser,
                                              b_scene.r.cfra,
                                              0,
                                              (b_engine.flag & blender::RE_ENGINE_PREVIEW) != 0),
              h_params);
        }
      }
    }
    node = tri;
  }
  else if (b_node.is_type("ShaderNodeTangent"_ustr)) {
    const auto &storage = *static_cast<blender::NodeShaderTangent *>(b_node.storage);
    TangentNode *tangent = graph->create_node<TangentNode>();
    tangent->set_direction_type((NodeTangentDirectionType)storage.direction_type);
    tangent->set_axis((NodeTangentAxis)storage.axis);
    tangent->set_attribute(ustring(storage.uv_map));
    node = tangent;
  }
  else if (b_node.is_type("ShaderNodeUVMap"_ustr)) {
    const auto &storage = *static_cast<blender::NodeShaderUVMap *>(b_node.storage);
    UVMapNode *uvm = graph->create_node<UVMapNode>();
    uvm->set_attribute(ustring(storage.uv_map));
    uvm->set_from_dupli(b_node.custom1);
    node = uvm;
  }
  else if (b_node.is_type("ShaderNodeBevel"_ustr)) {
    BevelNode *bevel = graph->create_node<BevelNode>();
    bevel->set_samples(b_node.custom1);
    node = bevel;
  }
  else if (b_node.is_type("ShaderNodeDisplacement"_ustr)) {
    DisplacementNode *disp = graph->create_node<DisplacementNode>();
    disp->set_space((NodeNormalMapSpace)b_node.custom1);
    node = disp;
  }
  else if (b_node.is_type("ShaderNodeVectorDisplacement"_ustr)) {
    VectorDisplacementNode *disp = graph->create_node<VectorDisplacementNode>();
    disp->set_space((NodeNormalMapSpace)b_node.custom1);
    disp->set_attribute(ustring(""));
    node = disp;
  }
  else if (b_node.is_type("ShaderNodeOutputAOV"_ustr)) {
    const auto &storage = *static_cast<blender::NodeShaderOutputAOV *>(b_node.storage);
    OutputAOVNode *aov = graph->create_node<OutputAOVNode>();
    aov->set_name(ustring(storage.name));
    node = aov;
  }
  else if (b_node.is_type("ShaderNodeRaycast"_ustr)) {
    RaycastNode *raycast = graph->create_node<RaycastNode>();
    raycast->set_only_local(b_node.custom1);
    raycast_add_output_attribute_sockets(raycast, b_node);
    node = raycast;
  }
  else if (b_node.is_type("GeometryNodeInputSceneTime"_ustr)) {
    node = graph->create_node<SceneTimeNode>();
  }

  if (node) {
    node->name = b_node.name;
  }

  return node;
}

static bool node_use_modified_socket_name(ShaderNode *node)
{
  if (node->special_type == SHADER_SPECIAL_TYPE_OSL) {
    return false;
  }

  return true;
}

static ShaderInput *node_find_input_by_name(const blender::bNode &b_node,
                                            ShaderNode *node,
                                            blender::bNodeSocket &b_socket)
{
  using blender::operator""_ustr;
  string name = b_socket.identifier;
  ShaderInput *input = node->input(name.c_str());

  if (!input && node_use_modified_socket_name(node)) {
    /* Different internal name for shader. */
    if (string_startswith(name, "Shader")) {
      string_replace(name, "Shader", "Closure");
    }

    /* Map mix node internal name for shader. */
    if (b_node.is_type("ShaderNodeMix"_ustr)) {
      if (string_endswith(name, "Factor_Float")) {
        string_replace(name, "Factor_Float", "Factor");
      }
      else if (string_endswith(name, "Factor_Vector")) {
        string_replace(name, "Factor_Vector", "Factor");
      }
      else if (string_endswith(name, "A_Float")) {
        string_replace(name, "A_Float", "A");
      }
      else if (string_endswith(name, "B_Float")) {
        string_replace(name, "B_Float", "B");
      }
      else if (string_endswith(name, "A_Color")) {
        string_replace(name, "A_Color", "A");
      }
      else if (string_endswith(name, "B_Color")) {
        string_replace(name, "B_Color", "B");
      }
      else if (string_endswith(name, "A_Vector")) {
        string_replace(name, "A_Vector", "A");
      }
      else if (string_endswith(name, "B_Vector")) {
        string_replace(name, "B_Vector", "B");
      }
    }

    input = node->input(name.c_str());

    if (!input) {
      /* Different internal numbering of two sockets with same name.
       * Note that the Blender convention for unique socket names changed
       * from . to _ at some point, so we check both to handle old files. */
      if (string_endswith(name, "_001")) {
        string_replace(name, "_001", "2");
      }
      else if (string_endswith(name, ".001")) {
        string_replace(name, ".001", "2");
      }
      else if (string_endswith(name, "_002")) {
        string_replace(name, "_002", "3");
      }
      else if (string_endswith(name, ".002")) {
        string_replace(name, ".002", "3");
      }
      else {
        name += "1";
      }

      input = node->input(name.c_str());
    }
  }

  return input;
}

static ShaderOutput *node_find_output_by_name(blender::bNode &b_node,
                                              ShaderNode *node,
                                              blender::bNodeSocket &b_socket)
{
  using blender::operator""_ustr;
  string name = b_socket.identifier;
  ShaderOutput *output = node->output(name.c_str());

  if (!output && node_use_modified_socket_name(node)) {
    /* Different internal name for shader. */
    if (name == "Shader") {
      name = "Closure";
      output = node->output(name.c_str());
    }
    /* Map internal name for shader. */
    if (b_node.is_type("ShaderNodeMix"_ustr)) {
      if (string_endswith(name, "Result_Float")) {
        string_replace(name, "Result_Float", "Result");
        output = node->output(name.c_str());
      }
      else if (string_endswith(name, "Result_Color")) {
        string_replace(name, "Result_Color", "Result");
        output = node->output(name.c_str());
      }
      else if (string_endswith(name, "Result_Vector")) {
        string_replace(name, "Result_Vector", "Result");
        output = node->output(name.c_str());
      }
    }
    else if (b_node.is_type("FunctionNodeInputVector"_ustr)) {
      /* FunctionNodeInputVector has an output called "Vector", and it uses ColorNode Cycles node
       * that has an output called "Color". */
      if (name == "Vector") {
        name = "Color";
        output = node->output(name.c_str());
      }
    }
  }

  return output;
}

static void add_nodes(Scene *scene,
                      blender::RenderEngine &b_engine,
                      blender::Main &b_data,
                      blender::Scene &b_scene,
                      blender::Depsgraph &b_depsgraph,
                      ShaderGraph *graph,
                      blender::bNodeTree &b_ntree,
                      const ProxyMap &proxy_input_map,
                      const ProxyMap &proxy_output_map);

static void add_nodes_inlined(Scene *scene,
                              blender::RenderEngine &b_engine,
                              blender::Main &b_data,
                              blender::Scene &b_scene,
                              blender::Depsgraph &b_depsgraph,
                              ShaderGraph *graph,
                              blender::bNodeTree &b_ntree,
                              const ProxyMap &proxy_input_map,
                              const ProxyMap &proxy_output_map)
{
  using blender::operator""_ustr;
  /* add nodes */
  PtrInputMap input_map;
  PtrOutputMap output_map;

  /* find the node to use for output if there are multiple */
  const blender::bNode *output_node = ntreeShaderOutputNode(&b_ntree, blender::SHD_OUTPUT_CYCLES);

  /* add nodes */
  for (blender::bNode *b_node : b_ntree.all_nodes()) {
    if (b_node->is_muted() || b_node->is_reroute()) {
      /* replace muted node with internal links */
      for (blender::bNodeInternalLink &b_link : b_node->runtime->internal_links) {
        blender::bNodeSocket *to_socket = b_link.out;
        const SocketType::Type to_socket_type = convert_socket_type(*to_socket);
        if (to_socket_type == SocketType::UNDEFINED) {
          continue;
        }

        ConvertNode *proxy = graph->create_node<ConvertNode>(to_socket_type, to_socket_type, true);

        /* Muted nodes can result in multiple Cycles input sockets mapping to the same Blender
         * input socket, so this needs to be a multimap. */
        input_map.emplace(b_link.in, proxy->inputs[0]);
        output_map[b_link.out] = proxy->outputs[0];
      }
    }
    else if (b_node->is_group()) {
      blender::bNodeTree *b_group_ntree = blender::id_cast<blender::bNodeTree *>(b_node->id);

      ProxyMap group_proxy_input_map;
      ProxyMap group_proxy_output_map;

      /* Add a proxy node for each socket
       * Do this even if the node group has no internal tree,
       * so that links have something to connect to and assert won't fail.
       */
      for (blender::bNodeSocket *b_input : b_node->input_sockets()) {
        const SocketType::Type input_type = convert_socket_type(*b_input);
        if (input_type == SocketType::UNDEFINED) {
          continue;
        }

        ConvertNode *proxy = graph->create_node<ConvertNode>(input_type, input_type, true);

        /* register the proxy node for internal binding */
        group_proxy_input_map[b_input->identifier] = proxy;

        input_map.emplace(b_input, proxy->inputs[0]);

        set_default_value(proxy->inputs[0], *b_input, b_data, b_ntree.id);
      }
      for (blender::bNodeSocket *b_output : b_node->output_sockets()) {
        const SocketType::Type output_type = convert_socket_type(*b_output);
        if (output_type == SocketType::UNDEFINED) {
          continue;
        }

        ConvertNode *proxy = graph->create_node<ConvertNode>(output_type, output_type, true);

        /* register the proxy node for internal binding */
        group_proxy_output_map[b_output->identifier] = proxy;

        output_map[b_output] = proxy->outputs[0];
      }

      if (b_group_ntree) {
        add_nodes(scene,
                  b_engine,
                  b_data,
                  b_scene,
                  b_depsgraph,
                  graph,
                  *b_group_ntree,
                  group_proxy_input_map,
                  group_proxy_output_map);
      }
    }
    else if (b_node->is_type("NodeGroupInput"_ustr)) {
      /* map each socket to a proxy node */
      for (blender::bNodeSocket *b_output : b_node->output_sockets()) {
        const ProxyMap::const_iterator proxy_it = proxy_input_map.find(b_output->identifier);
        if (proxy_it != proxy_input_map.end()) {
          ConvertNode *proxy = proxy_it->second;

          output_map[b_output] = proxy->outputs[0];
        }
      }
    }
    else if (b_node->is_type("NodeGroupOutput"_ustr)) {
      /* only the active group output is used */
      if (b_node->flag & blender::NODE_DO_OUTPUT) {
        /* map each socket to a proxy node */
        for (blender::bNodeSocket *b_input : b_node->input_sockets()) {
          const ProxyMap::const_iterator proxy_it = proxy_output_map.find(b_input->identifier);
          if (proxy_it != proxy_output_map.end()) {
            ConvertNode *proxy = proxy_it->second;

            input_map.emplace(b_input, proxy->inputs[0]);

            set_default_value(proxy->inputs[0], *b_input, b_data, b_ntree.id);
          }
        }
      }
    }
    /* TODO: All the previous cases can be removed? */
    else {
      ShaderNode *node = nullptr;

      if (b_node == output_node) {
        node = graph->output();
      }
      else {
        node = add_node(scene, b_engine, b_data, b_scene, graph, b_ntree, *b_node);
      }

      if (node) {
        /* map node sockets for linking */
        for (blender::bNodeSocket *b_input : b_node->input_sockets()) {
          if (!b_input->is_available()) {
            /* Skip unavailable sockets. */
            continue;
          }
          ShaderInput *input = node_find_input_by_name(*b_node, node, *b_input);
          if (!input) {
            /* XXX should not happen, report error? */
            continue;
          }
          input_map.emplace(b_input, input);

          set_default_value(input, *b_input, b_data, b_ntree.id);
        }
        for (blender::bNodeSocket *b_output : b_node->output_sockets()) {
          if (!b_output->is_available()) {
            /* Skip unavailable sockets. */
            continue;
          }
          ShaderOutput *output = node_find_output_by_name(*b_node, node, *b_output);
          if (!output) {
            /* XXX should not happen, report error? */
            continue;
          }
          output_map[b_output] = output;
        }
      }
    }
  }

  /* connect nodes */
  for (blender::bNodeLink *b_link : b_ntree.all_links()) {
    /* Ignore invalid links to avoid unwanted cycles created in graph.
     * Also ignore links with unavailable sockets. */
    if (!((b_link->flag & blender::NODE_LINK_VALID) != 0 && b_link->fromsock->is_available() &&
          b_link->tosock->is_available()) ||
        b_link->is_muted())
    {
      continue;
    }
    /* get blender link data */
    blender::bNodeSocket *b_from_sock = b_link->fromsock;
    blender::bNodeSocket *b_to_sock = b_link->tosock;

    ShaderOutput *output = nullptr;
    const PtrOutputMap::iterator output_it = output_map.find(b_from_sock);
    if (output_it != output_map.end()) {
      output = output_it->second;
    }

    /* either socket may be nullptr when the node was not exported, typically
     * because the node type is not supported */
    if (output != nullptr) {
      ShaderOutput *output = output_it->second;
      auto inputs = input_map.equal_range(b_to_sock);
      for (PtrInputMap::iterator input_it = inputs.first; input_it != inputs.second; ++input_it) {
        ShaderInput *input = input_it->second;
        if (input != nullptr) {
          graph->connect(output, input);
        }
      }
    }
  }
}

static void store_shader_node_errors(
    blender::Depsgraph &b_depsgraph,
    const blender::Span<blender::nodes::InlineShaderNodeTreeParams::ErrorMessage> errors)
{
  if (!DEG_is_active(&b_depsgraph)) {
    return;
  }
  for (const blender::nodes::InlineShaderNodeTreeParams::ErrorMessage &error : errors) {
    const blender::bNodeTree &tree = error.node->owner_tree();
    if (const blender::bNodeTree *tree_orig = DEG_get_original(&tree)) {
      std::lock_guard lock(tree_orig->runtime->shader_node_errors_mutex);
      tree_orig->runtime->shader_node_errors.lookup_or_add_default(error.node->identifier)
          .add({error.type, error.message});
    }
  }
}

static void add_nodes(Scene *scene,
                      blender::RenderEngine &b_engine,
                      blender::Main &b_data,
                      blender::Scene &b_scene,
                      blender::Depsgraph &b_depsgraph,
                      ShaderGraph *graph,
                      blender::bNodeTree &b_ntree,
                      const ProxyMap &proxy_input_map,
                      const ProxyMap &proxy_output_map)
{
  blender::bNodeTree *localtree = blender::bke::node_tree_add_tree(
      nullptr, (blender::StringRef(b_ntree.id.name) + " Inlined").c_str(), b_ntree.idname);
  blender::nodes::InlineShaderNodeTreeParams inline_params;
  inline_params.allow_preserving_repeat_zones = false;
  inline_params.target_engine_ = blender::SHD_OUTPUT_CYCLES;
  blender::nodes::inline_shader_node_tree(b_ntree, *localtree, inline_params);

  store_shader_node_errors(b_depsgraph, inline_params.r_error_messages);

  add_nodes_inlined(scene,
                    b_engine,
                    b_data,
                    b_scene,
                    b_depsgraph,
                    graph,
                    *localtree,
                    proxy_input_map,
                    proxy_output_map);

  BKE_id_free(nullptr, &localtree->id);
}

static void add_nodes(Scene *scene,
                      blender::RenderEngine &b_engine,
                      blender::Main &b_data,
                      blender::Scene &b_scene,
                      blender::Depsgraph &b_depsgraph,
                      ShaderGraph *graph,
                      blender::bNodeTree &b_ntree)
{
  static const ProxyMap empty_proxy_map;
  add_nodes(scene,
            b_engine,
            b_data,
            b_scene,
            b_depsgraph,
            graph,
            b_ntree,
            empty_proxy_map,
            empty_proxy_map);
}

/* Look up and constant fold all references to View Layer attributes. */
void BlenderSync::resolve_view_layer_attributes(Shader *shader,
                                                ShaderGraph *graph,
                                                blender::Depsgraph &b_depsgraph)
{
  bool updated = false;

  for (ShaderNode *node : graph->nodes) {
    if (node->is_a(AttributeNode::get_node_type())) {
      AttributeNode *attr_node = static_cast<AttributeNode *>(node);

      std::string real_name;
      const int type = blender_attribute_name_split_type(attr_node->get_attribute(), &real_name);

      if (type == blender::SHD_ATTRIBUTE_VIEW_LAYER) {
        /* Look up the value. */
        const blender::ViewLayer *b_layer = DEG_get_evaluated_view_layer(&b_depsgraph);
        const blender::Scene *b_scene = DEG_get_evaluated_scene(&b_depsgraph);
        float4 value;

        BKE_view_layer_find_rgba_attribute(b_scene, b_layer, real_name.c_str(), &value.x);

        /* Replace all outgoing links, using appropriate output types. */
        const float val_avg = (value.x + value.y + value.z) / 3.0f;

        for (ShaderOutput *output : node->outputs) {
          float val_float;
          float3 val_float3;

          if (output->type() == SocketType::FLOAT) {
            val_float = (output->name() == "Alpha") ? value.w : val_avg;
            val_float3 = make_float3(val_float);
          }
          else {
            val_float = val_avg;
            val_float3 = make_float3(value);
          }

          for (ShaderInput *sock : output->links) {
            if (sock->type() == SocketType::FLOAT) {
              sock->set(val_float);
            }
            else if (SocketType::is_float3(sock->type())) {
              sock->set(val_float3);
            }

            sock->constant_folded_in = true;
          }

          graph->disconnect(output);
        }

        /* Clear the attribute name to avoid further attempts to look up. */
        attr_node->set_attribute(ustring());
        updated = true;
      }
    }
  }

  if (updated) {
    shader_map.set_flag(shader, SHADER_WITH_LAYER_ATTRS);
  }
  else {
    shader_map.clear_flag(shader, SHADER_WITH_LAYER_ATTRS);
  }
}

bool BlenderSync::scene_attr_needs_recalc(Shader *shader, blender::Depsgraph &b_depsgraph)
{
  if (shader && shader_map.test_flag(shader, SHADER_WITH_LAYER_ATTRS)) {
    blender::Scene *scene = DEG_get_evaluated_scene(&b_depsgraph);

    return shader_map.check_recalc(&scene->id) ||
           shader_map.check_recalc(reinterpret_cast<blender::ID *>(scene->world)) ||
           shader_map.check_recalc(reinterpret_cast<blender::ID *>(scene->camera));
  }

  return false;
}

/* Sync Materials */

/* Native Decal Projector sync for Cycles GPU buffer + permanent shader hook. */
static Transform decal_mat_to_cycles_tfm(const float m[4][4])
{
  Transform t;
  t.x = make_float4(m[0][0], m[1][0], m[2][0], m[3][0]);
  t.y = make_float4(m[0][1], m[1][1], m[2][1], m[3][1]);
  t.z = make_float4(m[0][2], m[1][2], m[2][2], m[3][2]);
  return t;
}

static float4 decal_vec4(const float v[4])
{
  return make_float4(v[0], v[1], v[2], v[3]);
}

static constexpr uint32_t CYCLES_DECAL_CAP_ANY = (1u << 0);
static constexpr uint32_t CYCLES_DECAL_CAP_ALPHA_CLIP = (1u << 1);
static constexpr uint32_t CYCLES_DECAL_CAP_EMISSION = (1u << 2);

void BlenderSync::sync_decals(blender::Depsgraph &b_depsgraph)
{
  blender::Vector<const blender::Collection *> prev_collections = decal_collections_;
  uint64_t decal_topo_hash = 0;
  blender::BKE_decal_collect_scene_projectors(
      &b_depsgraph, decal_projectors_, decal_collections_, decal_topo_hash);

  const bool use_osl = (scene->shader_manager != nullptr && scene->shader_manager->use_osl());
  uint32_t new_caps = 0;
  if (!use_osl) {
    for (const blender::DecalProjectorEntry &src : decal_projectors_) {
      const blender::DecalPackedParams &p = src.params;
      if (p.size_opacity[3] <= 1e-4f) {
        continue;
      }
      new_caps |= CYCLES_DECAL_CAP_ANY;
      if ((p.flags0 & blender::DECAL_FLAG0_ALPHA_CLIP) != 0) {
        new_caps |= CYCLES_DECAL_CAP_ALPHA_CLIP;
      }
      const bool has_emi_src = (p.emission_color[0] > 1e-5f || p.emission_color[1] > 1e-5f ||
                                p.emission_color[2] > 1e-5f) ||
                               ((p.tex_flags & blender::DECAL_TEX_EMISSIVE) != 0u);
      if ((p.affects_flags & uint32_t(blender::MA_DECAL_AFFECT_EMISSION)) != 0u &&
          p.pbr_scalar[3] > 1e-5f && has_emi_src)
      {
        new_caps |= CYCLES_DECAL_CAP_EMISSION;
      }
    }
  }
  if (new_caps != decal_shader_caps_) {
    decal_shader_caps_ = new_caps;
    decal_shader_caps_changed_ = true;
  }

  vector<DecalEntry> entries;
  entries.reserve(decal_projectors_.size());

  const bool is_preview = (b_engine->flag & blender::RE_ENGINE_PREVIEW) != 0;
  for (const blender::DecalProjectorEntry &src : decal_projectors_) {
    const blender::DecalPackedParams &p = src.params;
    DecalEntry dst;
    dst.world_to_decal = decal_mat_to_cycles_tfm(p.world_to_decal);
    dst.normal_to_world = decal_mat_to_cycles_tfm(p.normal_to_world);
    dst.decal_to_world = decal_mat_to_cycles_tfm(p.decal_to_world);

    dst.size_opacity = decal_vec4(p.size_opacity);
    dst.pivot_edge_fade = decal_vec4(p.pivot_edge_fade);
    dst.uv_scale_bias = decal_vec4(p.uv_scale_bias);
    dst.fade_params = decal_vec4(p.fade_params);

    dst.base_color = decal_vec4(p.base_color);
    dst.alpha_params = decal_vec4(p.alpha_params);
    dst.color_params = decal_vec4(p.color_params);
    dst.proj_params0 = decal_vec4(p.proj_params0);
    dst.proj_params1 = decal_vec4(p.proj_params1);
    dst.height_params = decal_vec4(p.height_params);
    dst.pbr_scalar = decal_vec4(p.pbr_scalar);
    dst.remap0 = decal_vec4(p.remap0);
    dst.remap1 = decal_vec4(p.remap1);
    dst.emission_color = decal_vec4(p.emission_color);

    dst.affects_flags = p.affects_flags;
    dst.tex_flags = p.tex_flags;
    dst.object_layer_mask = p.object_layer_mask;
    dst.collection_bit = p.collection_bit;

    dst.use_layer_mask = p.use_layer_mask;
    dst.linking_mode = p.linking_mode;
    dst.color_blend_mode = p.color_blend_mode;
    dst.custom_alpha_channel = p.custom_alpha_channel;

    dst.height_source = p.height_source;
    dst.height_channel = p.height_channel;
    dst.height_parallax_mode = p.height_parallax_mode;
    dst.flags0 = p.flags0;

    dst.normal_blend_src = p.normal_blend_src;
    dst.proc_blend_mode = p.proc_blend_mode;
    dst.bump_blend_mode = p.bump_blend_mode;

    blender::Image *imgs[6] = {
        src.base_color_map,
        src.custom_alpha_map,
        src.normal_map,
        src.height_map,
        src.mask_map,
        src.emissive_map,
    };
    for (int i = 0; i < 6; i++) {
      blender::Image *b_img = imgs[i];
      if (!b_img) {
        continue;
      }
      ImageParams ip;
      ip.colorspace = ustring(b_img->colorspace_settings.name);
      ip.alpha_type = get_image_alpha_type(*b_img);
      ip.extension = EXTENSION_REPEAT;
      ip.interpolation = INTERPOLATION_LINEAR;
      blender::ImageUser iuser{};
      iuser.scene = b_scene;
      iuser.framenr = b_scene->r.cfra;
      if (image_is_builtin(*b_img, *b_engine)) {
        dst.image_handles[i] = scene->image_manager->add_image(
            make_unique<BlenderImageLoader>(b_img, &iuser, b_scene->r.cfra, 0, is_preview), ip);
      }
      else {
        const string filepath = image_user_file_path(*b_data, iuser, *b_img, b_scene->r.cfra);
        if (!filepath.empty()) {
          dst.image_handles[i] = scene->image_manager->add_image(filepath, ip);
        }
        else {
          dst.image_handles[i] = scene->image_manager->add_image(
              make_unique<BlenderImageLoader>(b_img, &iuser, b_scene->r.cfra, 0, is_preview), ip);
        }
      }
      const bool is_data = (i == 1 || i == 2 || i == 3 || i == 4) ||
                           ColorSpaceManager::colorspace_is_data(ip.colorspace);
      dst.image_compress_srgb[i] = !is_data;
      dst.image_unassociate_alpha[i] = !(is_data || ip.alpha_type == IMAGE_ALPHA_CHANNEL_PACKED ||
                                         ip.alpha_type == IMAGE_ALPHA_IGNORE);
    }

    entries.push_back(std::move(dst));
  }

  scene->decal_manager->set_decals(std::move(entries));

  if (decal_collections_ != prev_collections) {
    for (const auto &iter : object_map.key_to_scene_data()) {
      if (iter.first.parent) {
        object_map.set_recalc(iter.first.parent);
      }
      if (iter.first.ob) {
        object_map.set_recalc(iter.first.ob);
      }
    }
  }
  else if (!decal_collections_.is_empty()) {
    /* Also detect object membership changes inside existing active decal receiver collections
     * (e.g. moving an object into/out of a collection) without dereferencing object_map keys. */
    unordered_map<const void *, uint32_t> live_bits;
    blender::DEGObjectIterSettings iter_settings = {nullptr};
    iter_settings.depsgraph = &b_depsgraph;
    iter_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
    blender::DEGObjectIterData iter_data = {};
    iter_data.settings = &iter_settings;
    iter_data.graph = iter_settings.depsgraph;
    iter_data.flag = int(iter_settings.flags);
    blender::BLI_Iterator deg_iter = {};
    deg_iter.valid = true;
    for (blender::DEG_iterator_objects_begin(&deg_iter, &iter_data); deg_iter.valid;
         blender::DEG_iterator_objects_next(&deg_iter))
    {
      const blender::Object *b_ob = static_cast<const blender::Object *>(deg_iter.current);
      if (b_ob == nullptr) {
        continue;
      }
      const uint32_t bits = blender::BKE_decal_object_collection_bits(b_ob, decal_collections_);
      live_bits[b_ob] = bits;
      if (const blender::Object *b_orig = blender::DEG_get_original(
              const_cast<blender::Object *>(b_ob)))
      {
        live_bits[b_orig] = bits;
      }
    }
    blender::DEG_iterator_objects_end(&deg_iter);

    for (const auto &iter : object_map.key_to_scene_data()) {
      const Object *ccl_obj = iter.second;
      if (ccl_obj == nullptr) {
        continue;
      }
      const auto it_ob = iter.first.ob ? live_bits.find(iter.first.ob) : live_bits.end();
      const auto it_parent = (it_ob == live_bits.end() && iter.first.parent) ?
                                 live_bits.find(iter.first.parent) :
                                 live_bits.end();
      const auto it = (it_ob != live_bits.end()) ? it_ob : it_parent;
      if (it != live_bits.end() && it->second != ccl_obj->get_decal_collection_bits()) {
        if (iter.first.parent) {
          object_map.set_recalc(iter.first.parent);
        }
        if (iter.first.ob) {
          object_map.set_recalc(iter.first.ob);
        }
      }
    }
  }
}

static bool cycles_is_decal_target_closure(const ShaderNode *node)
{
  const NodeType *t = node->type;
  return (t == DiffuseBsdfNode::get_node_type() || t == GlossyBsdfNode::get_node_type() ||
          t == EmissionNode::get_node_type() || t == SubsurfaceScatteringNode::get_node_type() ||
          t == TranslucentBsdfNode::get_node_type() || t == ToonBsdfNode::get_node_type() ||
          t == SheenBsdfNode::get_node_type() || t == GlassBsdfNode::get_node_type() ||
          t == RefractionBsdfNode::get_node_type() || t == MetallicBsdfNode::get_node_type());
}

static void cycles_collect_decal_closures(ShaderNode *node,
                                          set<ShaderNode *> &visited,
                                          vector<PrincipledBsdfNode *> &r_principled,
                                          vector<ShaderNode *> &r_other,
                                          const int depth)
{
  if (!node || depth > 8 || visited.find(node) != visited.end()) {
    return;
  }
  visited.insert(node);
  if (node->type == PrincipledBsdfNode::get_node_type()) {
    r_principled.push_back(static_cast<PrincipledBsdfNode *>(node));
    return;
  }
  if (cycles_is_decal_target_closure(node)) {
    r_other.push_back(node);
    return;
  }
  for (ShaderInput *in : node->inputs) {
    if (in->type() == SocketType::CLOSURE && in->link) {
      cycles_collect_decal_closures(in->link->parent, visited, r_principled, r_other, depth + 1);
    }
  }
}

static void cycles_inject_decals_into_graph(ShaderGraph *graph, const uint32_t decal_caps)
{
  if (!graph || (decal_caps & CYCLES_DECAL_CAP_ANY) == 0u) {
    return;
  }
  ShaderInput *surf_in = graph->output()->input("Surface");
  if (!surf_in || !surf_in->link) {
    return;
  }

  const bool need_alpha_clip = (decal_caps & CYCLES_DECAL_CAP_ALPHA_CLIP) != 0u;
  const bool need_emission = (decal_caps & CYCLES_DECAL_CAP_EMISSION) != 0u;

  set<ShaderNode *> visited;
  vector<PrincipledBsdfNode *> bsdfs;
  vector<ShaderNode *> other_closures;
  cycles_collect_decal_closures(surf_in->link->parent, visited, bsdfs, other_closures, 0);

  for (PrincipledBsdfNode *bsdf : bsdfs) {
    auto detach_input = [&](const char *name) -> std::pair<ShaderOutput *, ShaderInput *> {
      ShaderInput *in = bsdf->input(name);
      ShaderOutput *prev = in ? in->link : nullptr;
      if (prev) {
        graph->disconnect(in);
      }
      return {prev, in};
    };

    auto ch_base = detach_input("Base Color");
    auto ch_metal = detach_input("Metallic");
    auto ch_rough = detach_input("Roughness");
    auto ch_normal = detach_input("Normal");
    std::pair<ShaderOutput *, ShaderInput *> ch_alpha = {nullptr, nullptr};
    std::pair<ShaderOutput *, ShaderInput *> ch_emi_col = {nullptr, nullptr};
    std::pair<ShaderOutput *, ShaderInput *> ch_emi_str = {nullptr, nullptr};
    if (need_alpha_clip) {
      ch_alpha = detach_input("Alpha");
    }
    if (need_emission) {
      ch_emi_col = detach_input("Emission Color");
      ch_emi_str = detach_input("Emission Strength");
    }

    /* Single permanent DecalEvaluateNode; loops over kernel_data.decals at shade time. */
    DecalEvaluateNode *dn = graph->create_node<DecalEvaluateNode>();
    dn->set_base_color(bsdf->get_base_color());
    dn->set_metallic(bsdf->get_metallic());
    dn->set_roughness(bsdf->get_roughness());
    dn->set_alpha(bsdf->get_alpha());
    dn->set_emission_color(bsdf->get_emission_color());
    dn->set_emission_strength(bsdf->get_emission_strength());

    auto connect_channel = [&](std::pair<ShaderOutput *, ShaderInput *> &ch, const char *sock) {
      if (ch.first) {
        graph->connect(ch.first, dn->input(sock));
      }
      if (ch.second) {
        graph->connect(dn->output(sock), ch.second);
      }
    };

    connect_channel(ch_base, "Base Color");
    connect_channel(ch_metal, "Metallic");
    connect_channel(ch_rough, "Roughness");
    connect_channel(ch_normal, "Normal");
    if (need_alpha_clip) {
      connect_channel(ch_alpha, "Alpha");
    }
    if (need_emission) {
      connect_channel(ch_emi_col, "Emission Color");
      connect_channel(ch_emi_str, "Emission Strength");
    }
  }

  /* Support non-Principled surface closures (Diffuse, Glossy, Emission, etc.). */
  DecalEvaluateNode *root_dn = nullptr;
  for (ShaderNode *closure_node : other_closures) {
    auto detach_input = [&](const char *name) -> std::pair<ShaderOutput *, ShaderInput *> {
      ShaderInput *in = closure_node->input(name);
      ShaderOutput *prev = in ? in->link : nullptr;
      if (prev) {
        graph->disconnect(in);
      }
      return {prev, in};
    };

    const char *color_sock_name = closure_node->input("Color")      ? "Color" :
                                  closure_node->input("Base Color") ? "Base Color" :
                                                                      nullptr;
    auto ch_color = color_sock_name ? detach_input(color_sock_name) :
                                      std::pair<ShaderOutput *, ShaderInput *>{nullptr, nullptr};
    auto ch_rough = detach_input("Roughness");
    auto ch_normal = detach_input("Normal");

    DecalEvaluateNode *dn = graph->create_node<DecalEvaluateNode>();
    if (ch_color.second) {
      dn->set_base_color(closure_node->get_float3(ch_color.second->socket_type));
    }
    if (closure_node->type == GlossyBsdfNode::get_node_type() ||
        closure_node->type == MetallicBsdfNode::get_node_type())
    {
      dn->set_metallic(1.0f);
    }
    if (ch_rough.second) {
      dn->set_roughness(closure_node->get_float(ch_rough.second->socket_type));
    }
    dn->set_alpha(1.0f);
    dn->set_emission_color(zero_float3());
    dn->set_emission_strength(0.0f);

    if (ch_color.first) {
      graph->connect(ch_color.first, dn->input("Base Color"));
    }
    if (ch_color.second) {
      graph->connect(dn->output("Base Color"), ch_color.second);
    }
    if (ch_rough.first) {
      graph->connect(ch_rough.first, dn->input("Roughness"));
    }
    if (ch_rough.second) {
      graph->connect(dn->output("Roughness"), ch_rough.second);
    }
    if (ch_normal.first) {
      graph->connect(ch_normal.first, dn->input("Normal"));
    }
    if (ch_normal.second) {
      graph->connect(dn->output("Normal"), ch_normal.second);
    }
    if (!root_dn) {
      root_dn = dn;
    }
  }

  /* Apply decal emission at surface root when no Principled BSDF owns the output, and wrap the
   * surface root with Alpha Clip whenever ANY non-Principled closure is present (including mixed
   * Principled + Emission/Glossy/Diffuse materials) so all closures clip cleanly in decal holes. */
  const bool need_root_emission = bsdfs.empty() && need_emission;
  const bool need_root_alpha_clip = need_alpha_clip;
  if (root_dn != nullptr && (need_root_emission || need_root_alpha_clip)) {
    ShaderOutput *cur_surf = surf_in->link;
    graph->disconnect(surf_in);

    if (need_root_emission) {
      EmissionNode *emi = graph->create_node<EmissionNode>();
      graph->connect(root_dn->output("Emission Color"), emi->input("Color"));
      graph->connect(root_dn->output("Emission Strength"), emi->input("Strength"));

      AddClosureNode *add_cl = graph->create_node<AddClosureNode>();
      graph->connect(cur_surf, add_cl->input("Closure1"));
      graph->connect(emi->output("Emission"), add_cl->input("Closure2"));
      cur_surf = add_cl->output("Closure");
    }

    if (need_root_alpha_clip) {
      TransparentBsdfNode *transp = graph->create_node<TransparentBsdfNode>();
      transp->set_color(one_float3());

      MixClosureNode *mix_cl = graph->create_node<MixClosureNode>();
      graph->connect(root_dn->output("Alpha"), mix_cl->input("Fac"));
      graph->connect(transp->output("BSDF"), mix_cl->input("Closure1"));
      graph->connect(cur_surf, mix_cl->input("Closure2"));
      cur_surf = mix_cl->output("Closure");
    }

    graph->connect(cur_surf, surf_in);
  }
}

void BlenderSync::sync_materials(blender::Depsgraph &b_depsgraph,
                                 bool update_all,
                                 bool update_time)
{
  shader_map.set_default(scene->default_surface);

  TaskPool pool;
  set<Shader *> updated_shaders;

  /* When consecutive view layers to be rendered have different AOVs or if those AOVs are merely
   * reordered, the AOV offsets in the shaders that have AOV output nodes must be updated via
   * OutputAOVNode::simplify_settings() further down the line.
   * This tracking ensures that the inputs of the AOV output nodes are connected when needed,
   * disconnected when not, and that the offsets, which also depend on the data types, are correct.
   * Storing the new AOV data must take place even if no shaders are affected so the new data
   * is available as the old data when the next view layer is rendered, but the check could be
   * deferred.
   */
  blender::Vector<std::pair<std::string, int>> new_shader_view_layer_aovs;
  /* Store info on the new AOVs. */
  blender::ViewLayer *const b_view_layer = DEG_get_evaluated_view_layer(&b_depsgraph);
  for (blender::ViewLayerAOV &b_aov : b_view_layer->aovs) {
    if ((b_aov.flag & blender::AOV_CONFLICT) != 0) {
      continue;
    }
    new_shader_view_layer_aovs.append({b_aov.name, b_aov.type});
  }
  const bool aovs_changed_between_view_layers = new_shader_view_layer_aovs !=
                                                shader_view_layer_aovs;
  const bool force_decal_resync = decal_shader_caps_changed_;
  decal_shader_caps_changed_ = false;

  /* Ensure objects with no material assigned (scene->default_surface) also receive decals. */
  if (scene->default_surface != nullptr && (update_all || force_decal_resync)) {
    unique_ptr<ShaderGraph> def_graph = make_unique<ShaderGraph>();
    PrincipledBsdfNode *def_bsdf = def_graph->create_node<PrincipledBsdfNode>();
    def_bsdf->set_base_color(make_float3(0.8f, 0.8f, 0.8f));
    def_bsdf->set_roughness(0.5f);
    def_graph->connect(def_bsdf->output("BSDF"), def_graph->output()->input("Surface"));
    if (decal_shader_caps_ != 0u) {
      cycles_inject_decals_into_graph(def_graph.get(), decal_shader_caps_);
    }
    scene->default_surface->set_graph(std::move(def_graph));
    scene->default_surface->tag_update(scene);
  }

  blender::DEGIDIterData data{};
  data.graph = &b_depsgraph;
  ITER_BEGIN (blender::DEG_iterator_ids_begin,
              blender::DEG_iterator_ids_next,
              blender::DEG_iterator_ids_end,
              &data,
              blender::ID *,
              b_id)
  {
    if (b_id->id_type() != blender::ID_MA) {
      continue;
    }

    blender::Material &b_mat = blender::id_cast<blender::Material &>(*b_id);
    if ((b_mat.decal_flag & blender::MA_DECAL_IS_DECAL) != 0) {
      /* Decal materials are packed into KernelDecal via sync_decals(), not SVM surface shaders. */
      continue;
    }
    Shader *shader;

    /* test if we need to sync */
    const bool mat_receives_decals = (b_mat.decal_flag &
                                      (blender::MA_DECAL_IS_DECAL |
                                       blender::MA_DECAL_DISABLE_RECEIVE)) == 0;
    if (shader_map.add_or_update(&shader, &b_mat.id) || update_all || force_decal_resync ||
        scene_attr_needs_recalc(shader, b_depsgraph) || aovs_changed_between_view_layers ||
        (shader->has_time_dependency && update_time))
    {
      unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();

      shader->name = BKE_id_name(b_mat.id);
      shader->set_pass_id(b_mat.index);

      /* create nodes */
      if (b_mat.nodetree) {
        add_nodes(scene, *b_engine, *b_data, *b_scene, b_depsgraph, graph.get(), *b_mat.nodetree);
      }
      else {
        DiffuseBsdfNode *diffuse = graph->create_node<DiffuseBsdfNode>();
        diffuse->set_color(make_float3(b_mat.r, b_mat.g, b_mat.b));

        ShaderNode *out = graph->output();
        graph->connect(diffuse->output("BSDF"), out->input("Surface"));
      }

      resolve_view_layer_attributes(shader, graph.get(), b_depsgraph);

      if (mat_receives_decals && decal_shader_caps_ != 0u) {
        cycles_inject_decals_into_graph(graph.get(), decal_shader_caps_);
      }

      /* settings */
      blender::PointerRNA mat_rna_ptr = RNA_id_pointer_create(&b_mat.id);
      blender::PointerRNA cmat = RNA_pointer_get(&mat_rna_ptr, "cycles");
      shader->set_emission_sampling_method(get_emission_sampling(cmat));
      shader->set_use_transparent_shadow(b_mat.blend_flag & blender::MA_BL_TRANSPARENT_SHADOW);
      shader->set_use_bump_map_correction(get_boolean(cmat, "use_bump_map_correction"));
      shader->set_volume_sampling_method(get_volume_sampling(cmat));
      shader->set_volume_interpolation_method(get_volume_interpolation(cmat));
      shader->set_volume_step_rate(get_float(cmat, "volume_step_rate"));
      shader->set_displacement_method(get_displacement_method(b_mat));

      shader->set_graph(std::move(graph));

      /* By simplifying the shader graph as soon as possible, some
       * redundant shader nodes might be removed which prevents loading
       * unnecessary attributes later.
       *
       * However, since graph simplification also accounts for mix
       * weight, this would cause frequent expensive resyncs in interactive
       * sessions, so for those sessions optimization is only performed
       * right before compiling.
       */
      if (!preview) {
        pool.push([graph = shader->graph.get(), scene = scene] { graph->simplify(scene); });
        /* NOTE: Update shaders out of the threads since those routines
         * are accessing and writing to a global context.
         */
        updated_shaders.insert(shader);
      }
      else {
        /* NOTE: Update tagging can access links which are being
         * optimized out.
         */
        shader->tag_update(scene);
      }
    }
  }
  ITER_END;

  pool.wait_work();

  /* Info on the new AOVs becomes info on the old AOVs. */
  shader_view_layer_aovs = std::move(new_shader_view_layer_aovs);

  for (Shader *shader : updated_shaders) {
    shader->tag_update(scene);
  }
}

/* -------------------------------------------------------------------- */
/* Unity 6000.3.9f1 HDRP Physically Based Sky (Cycles parity with EEVEE) */
/* -------------------------------------------------------------------- */

namespace {

static constexpr float PBS_PI = 3.14159265359f;
static constexpr float PBS_INV_PI = 0.31830988618f;
static constexpr float PBS_PLANET_RADIUS = 6378100.0f;
static constexpr float PBS_AIR_SCALE_H = 8000.0f;
static constexpr float PBS_AER_SCALE_H = 1200.0f;
static constexpr float PBS_ATM_RADIUS = 6433362.0f;
static constexpr float PBS_OZONE_MIN_ALT = 20000.0f;
static constexpr float PBS_OZONE_WIDTH = 20000.0f;
static constexpr float PBS_OZONE_START = 6398100.0f;
static constexpr float PBS_OZONE_END = 6418100.0f;
static constexpr float PBS_ISOTROPIC_PHASE = 0.07957747154f;
static constexpr float PBS_SKY_RADIANCE_SCALE = 1.0f;
static constexpr int PBS_MAX_SUNS = 4;

struct PbsSunData {
  float3 dir;
  float energy;
  float3 color;
  float angular_radius;
};

struct PbsSkyParams {
  blender::WorldPbsAtmCoeffs coeffs = {};
  float altitude = 100.0f;
  float sun_intensity = 1.0f;
  float exposure_mul = 1.0f;
  bool use_sun_disc = true;
  float3 horizon_tint = make_float3(1.0f, 1.0f, 1.0f);
  float3 zenith_tint = make_float3(1.0f, 1.0f, 1.0f);
  float3 ground_color = make_float3(0.12f, 0.10f, 0.09f);
  float color_sat = 1.0f;
  float hz_x = 1e-5f;
  float hz_y = 0.0f;
  int sun_count = 0;
  PbsSunData suns[PBS_MAX_SUNS] = {};
  uint64_t hash = 0;
};

struct PbsAtmosphere {
  float3 air_ext;
  float3 air_scat;
  float aer_ext;
  float3 aer_scat;
  float3 ozone_ext;
  float aer_g;
  float aer_phase_const;
  float air_scale_h;
  float aer_scale_h;
  float air_falloff;
  float aer_falloff;
  float atm_radius;
  float ozone_scale;
  float ozone_offset;
};

static inline PbsAtmosphere pbs_make_atmosphere(const PbsSkyParams &p)
{
  const blender::WorldPbsAtmCoeffs &c = p.coeffs;
  const float g = clamp(c.aer_anisotropy, -0.95f, 0.95f);

  PbsAtmosphere atm;
  atm.air_ext = make_float3(c.air_ext[0], c.air_ext[1], c.air_ext[2]);
  atm.air_scat = make_float3(c.air_scat[0], c.air_scat[1], c.air_scat[2]);
  atm.aer_ext = c.aer_ext;
  atm.aer_scat = make_float3(c.aer_scat[0], c.aer_scat[1], c.aer_scat[2]);
  atm.ozone_ext = make_float3(c.ozone_ext[0], c.ozone_ext[1], c.ozone_ext[2]);
  atm.aer_g = g;
  atm.aer_phase_const = (3.0f / (8.0f * PBS_PI)) * (1.0f - g * g) / (2.0f + g * g);
  atm.air_scale_h = max(c.air_scale_h, 10.0f);
  atm.aer_scale_h = max(c.aer_scale_h, 10.0f);
  atm.air_falloff = 1.0f / atm.air_scale_h;
  atm.aer_falloff = 1.0f / atm.aer_scale_h;
  atm.atm_radius = max(c.atm_radius, PBS_PLANET_RADIUS + 1000.0f);
  atm.ozone_scale = 2.0f / PBS_OZONE_WIDTH;
  atm.ozone_offset = -2.0f * PBS_OZONE_MIN_ALT / PBS_OZONE_WIDTH - 1.0f;
  return atm;
}

static inline float pbs_rayleigh_phase(const float cos_theta)
{
  return (3.0f / (16.0f * PBS_PI)) * (1.0f + cos_theta * cos_theta);
}

static inline float pbs_aerosol_phase(const PbsAtmosphere &atm, const float cos_theta)
{
  const float g = atm.aer_g;
  const float num = 1.0f + cos_theta * cos_theta;
  const float denom = max(1.0f + g * g - 2.0f * g * cos_theta, 1e-4f);
  return atm.aer_phase_const * (num / (denom * sqrtf(denom)));
}

static inline float pbs_ozone_density(const PbsAtmosphere &atm, const float height)
{
  return clamp(1.0f - fabsf(height * atm.ozone_scale + atm.ozone_offset), 0.0f, 1.0f);
}

static inline float3 pbs_extinction(const PbsAtmosphere &atm, const float height)
{
  const float d_mie = expf(-height * atm.aer_falloff);
  const float d_ray = expf(-height * atm.air_falloff);
  const float d_ozo = pbs_ozone_density(atm, height);
  return make_float3(
      max(d_mie * atm.aer_ext + d_ray * atm.air_ext.x + d_ozo * atm.ozone_ext.x, 1e-12f),
      max(d_mie * atm.aer_ext + d_ray * atm.air_ext.y + d_ozo * atm.ozone_ext.y, 1e-12f),
      max(d_mie * atm.aer_ext + d_ray * atm.air_ext.z + d_ozo * atm.ozone_ext.z, 1e-12f));
}

static inline float2 pbs_intersect_sphere(const float sphere_r,
                                          const float cos_chi,
                                          const float radial_dist)
{
  const float rcp_r = 1.0f / max(radial_dist, 1.0f);
  const float ratio = sphere_r * rcp_r;
  const float d = ratio * ratio - clamp(1.0f - cos_chi * cos_chi, 0.0f, 1.0f);
  if (d < 0.0f) {
    return make_float2(-1.0f, -1.0f);
  }
  const float sd = sqrtf(d);
  return radial_dist * make_float2(-cos_chi - sd, -cos_chi + sd);
}

static inline float pbs_cos_horizon(const float r)
{
  const float sin_hor = min(PBS_PLANET_RADIUS / max(r, PBS_PLANET_RADIUS), 1.0f);
  return -sqrtf(max(1.0f - sin_hor * sin_hor, 0.0f));
}

static inline float pbs_chapman_upper(const float z, const float cos_theta)
{
  const float c = cos_theta;
  const float n = 0.761643f * ((1.0f + 2.0f * z) - (c * c * z));
  const float d = c * z + sqrtf(max(z * (1.47721f + 0.273828f * (c * c * z)), 1e-6f));
  return 0.5f * c + (n / max(d, 1e-6f));
}

static inline float pbs_chapman_horiz(const float z)
{
  const float inv_sqrt_z = 1.0f / sqrtf(max(z, 1e-6f));
  const float s = z * inv_sqrt_z;
  return 0.626657f * (inv_sqrt_z + 2.0f * s);
}

static inline float pbs_ozone_optical_depth(const PbsAtmosphere &atm,
                                            const float r,
                                            const float cos_theta)
{
  const float2 t_in = pbs_intersect_sphere(PBS_OZONE_START, cos_theta, r);
  const float2 t_out = pbs_intersect_sphere(PBS_OZONE_END, cos_theta, r);
  float t_entry, t_exit, t_entry2, t_exit2;

  if (t_in.x < 0.0f && t_in.y >= 0.0f) {
    t_entry = t_in.y;
    t_exit2 = max(t_out.y, t_entry);
    t_entry2 = t_exit = (t_exit2 - t_entry) * 0.5f;
  }
  else {
    t_entry = max(t_out.x, 0.0f);
    t_exit = (t_in.x >= 0.0f) ? t_in.x : max(t_out.y, 0.0f);
    if (t_in.x >= 0.0f && t_out.y > t_in.y) {
      t_entry2 = t_in.y;
      t_exit2 = t_out.y;
    }
    else {
      t_exit2 = t_exit;
      t_entry2 = t_exit = (t_exit2 - t_entry) * 0.5f;
    }
  }

  float od = 0.0f;
  const float dt1 = max(t_exit - t_entry, 0.0f) * 0.5f;
  const float dt2 = max(t_exit2 - t_entry2, 0.0f) * 0.5f;
  for (int i = 0; i < 2; i++) {
    const float f = (float(i) + 0.5f) * 0.5f;
    const float t1 = t_entry + (t_exit - t_entry) * f;
    const float t2 = t_entry2 + (t_exit2 - t_entry2) * f;
    const float h1 = sqrtf(max(r * r + t1 * (2.0f * r * cos_theta + t1), 0.0f)) -
                     PBS_PLANET_RADIUS;
    const float h2 = sqrtf(max(r * r + t2 * (2.0f * r * cos_theta + t2), 0.0f)) -
                     PBS_PLANET_RADIUS;
    od += pbs_ozone_density(atm, h1) * dt1 + pbs_ozone_density(atm, h2) * dt2;
  }
  return od * 0.6f;
}

static inline float3 pbs_optical_depth(const PbsAtmosphere &atm,
                                       const float r,
                                       const float cos_theta,
                                       const bool above_horizon)
{
  const float zx = atm.air_falloff * r;
  const float zy = atm.aer_falloff * r;
  const float Zx = atm.air_falloff * PBS_PLANET_RADIUS;
  const float Zy = atm.aer_falloff * PBS_PLANET_RADIUS;
  const float sin_theta = sqrtf(clamp(1.0f - cos_theta * cos_theta, 0.0f, 1.0f));

  float chx = pbs_chapman_upper(zx, fabsf(cos_theta)) * expf(min(Zx - zx, 40.0f));
  float chy = pbs_chapman_upper(zy, fabsf(cos_theta)) * expf(min(Zy - zy, 40.0f));

  if (!above_horizon) {
    const float sin_g = (r / PBS_PLANET_RADIUS) * sin_theta;
    const float cos_g = sqrtf(clamp(1.0f - sin_g * sin_g, 0.0f, 1.0f));
    chx = max(pbs_chapman_upper(Zx, cos_g) - chx, 0.0f);
    chy = max(pbs_chapman_upper(Zy, cos_g) - chy, 0.0f);
  }
  else if (cos_theta < 0.0f) {
    const float z0x = zx * sin_theta;
    const float z0y = zy * sin_theta;
    chx = max(2.0f * pbs_chapman_horiz(z0x) * expf(min(Zx - z0x, 40.0f)) - chx, 0.0f);
    chy = max(2.0f * pbs_chapman_horiz(z0y) * expf(min(Zy - z0y, 40.0f)) - chy, 0.0f);
  }

  const float oz = above_horizon ? pbs_ozone_optical_depth(atm, r, cos_theta) : 0.0f;
  return (chx * atm.air_scale_h) * atm.air_ext +
         (chy * atm.aer_scale_h) * make_float3(atm.aer_ext, atm.aer_ext, atm.aer_ext) +
         oz * atm.ozone_ext;
}

static inline float3 pbs_sun_transmittance(const PbsAtmosphere &atm,
                                           const float cos_theta,
                                           const float r)
{
  if (cos_theta < pbs_cos_horizon(r)) {
    return zero_float3();
  }
  const float3 od = pbs_optical_depth(atm, r, cos_theta, true);
  return make_float3(expf(-od.x), expf(-od.y), expf(-od.z));
}

static inline float3 pbs_eval_sky_dir(const PbsSkyParams &p,
                                      const PbsAtmosphere &atm,
                                      const float3 &V)
{
  if (p.sun_count <= 0) {
    return zero_float3();
  }
  const float cam_alt = max(p.altitude, 1.0f);
  const float3 up = make_float3(0.0f, 0.0f, 1.0f);
  const float r0 = PBS_PLANET_RADIUS + cam_alt;
  const float3 O = up * r0;
  const float cos_chi = dot(up, V);
  const float cos_hor = pbs_cos_horizon(r0);
  const bool above_horizon = (cos_chi >= cos_hor);

  const float2 t_atm = pbs_intersect_sphere(atm.atm_radius, cos_chi, r0);
  float t_exit = max(t_atm.y, 0.0f);
  float3 ground_rad = zero_float3();

  float3 sun_cols[PBS_MAX_SUNS];
  float sun_ray_phase[PBS_MAX_SUNS];
  float sun_mie_phase[PBS_MAX_SUNS];
  for (int li = 0; li < p.sun_count; li++) {
    sun_cols[li] = p.suns[li].color * max(p.suns[li].energy, 0.0f);
    const float ldv = dot(p.suns[li].dir, V);
    sun_ray_phase[li] = pbs_rayleigh_phase(ldv);
    sun_mie_phase[li] = pbs_aerosol_phase(atm, ldv);
  }

  /* Normalized Rayleigh tint derived from actual atmosphere coefficients. */
  const float ray_max = max(max(atm.air_scat.x, atm.air_scat.y), max(atm.air_scat.z, 1e-12f));
  const float3 ray_tint = atm.air_scat / ray_max;

  if (!above_horizon) {
    const float2 t_grd = pbs_intersect_sphere(PBS_PLANET_RADIUS, cos_chi, r0);
    if (t_grd.x > 0.0f) {
      t_exit = t_grd.x;
      const float3 gP = O + t_exit * V;
      const float3 gN = normalize(gP);
      const float3 g_brdf = PBS_INV_PI * p.ground_color;
      float3 g_sum = zero_float3();
      for (int li = 0; li < p.sun_count; li++) {
        const float3 &Li = p.suns[li].dir;
        const float NdotL = max(dot(gN, Li), 0.0f);
        const float3 g_trans = pbs_sun_transmittance(atm, dot(gN, Li), PBS_PLANET_RADIUS);
        const float3 g_amb = (g_trans * 0.5f + ray_tint * (0.04f * NdotL)) *
                             (max(dot(up, Li), 0.0f) * 0.14f);
        g_sum += sun_cols[li] * (g_trans * NdotL + g_amb);
      }
      ground_rad = g_brdf * g_sum;
    }
  }

  const int SAMPLES = 24;
  float3 sky_color = zero_float3();
  float3 transmittance = make_float3(1.0f, 1.0f, 1.0f);

  for (int s = 0; s < SAMPLES; s++) {
    const float f0 = float(s) / float(SAMPLES);
    const float f1 = float(s + 1) / float(SAMPLES);
    const float t0 = f0 * f0 * t_exit;
    const float t1 = f1 * f1 * t_exit;
    const float t = 0.5f * (t0 + t1);
    const float dt = t1 - t0;

    const float3 P = O + t * V;
    const float r = max(len(P), PBS_PLANET_RADIUS);
    const float3 N = P / r;
    const float height = r - PBS_PLANET_RADIUS;

    const float d_air = expf(-height * atm.air_falloff);
    const float d_aer = expf(-height * atm.aer_falloff);
    const float3 air_s = atm.air_scat * d_air;
    const float3 aer_s = atm.aer_scat * d_aer;
    const float3 scat_ms = air_s + aer_s;
    const float3 sigma_e = pbs_extinction(atm, height);
    const float3 seg_t = make_float3(
        expf(-sigma_e.x * dt), expf(-sigma_e.y * dt), expf(-sigma_e.z * dt));

    float3 S = zero_float3();
    const float3 ray_frac = make_float3(
        air_s.x / max(sigma_e.x, 1e-12f),
        air_s.y / max(sigma_e.y, 1e-12f),
        air_s.z / max(sigma_e.z, 1e-12f));
    for (int li = 0; li < p.sun_count; li++) {
      const float cos_sun = dot(N, p.suns[li].dir);
      const float3 sun_t = pbs_sun_transmittance(atm, cos_sun, r);
      const float3 single_s = sun_t * (air_s * sun_ray_phase[li] + aer_s * sun_mie_phase[li]);

      const float ms_elev = max(cos_sun, 0.0f);
      const float3 ms_lum = (sun_t * (0.22f * ray_frac + 0.08f * p.ground_color * ms_elev) +
                             ray_frac * (0.04f * max(cos_sun + 0.2f, 0.0f))) *
                            PBS_ISOTROPIC_PHASE;
      S += sun_cols[li] * (single_s + ms_lum * scat_ms * 1.4f);
    }

    const float3 s_int = make_float3((S.x - S.x * seg_t.x) / sigma_e.x,
                                     (S.y - S.y * seg_t.y) / sigma_e.y,
                                     (S.z - S.z * seg_t.z) / sigma_e.z);
    sky_color += transmittance * s_int;
    transmittance *= seg_t;
  }

  float3 out_col = (sky_color + ground_rad) * PBS_SKY_RADIANCE_SCALE;

  const float lum = dot(out_col, make_float3(0.2126f, 0.7152f, 0.0722f));
  out_col = make_float3(lum, lum, lum) * (1.0f - p.color_sat) + out_col * p.color_sat;

  const float hor_angle = acosf(clamp(cos_hor, -1.0f, 1.0f));
  const float chi_angle = acosf(clamp(cos_chi, -1.0f, 1.0f));
  const float nrm_angle = clamp((hor_angle - chi_angle) / max(hor_angle, 1e-4f), 0.0f, 1.0f);
  const float et = clamp(expf(p.hz_x * nrm_angle) * p.hz_y - p.hz_y, 0.0f, 1.0f);
  const float3 tint = p.horizon_tint * (1.0f - et) + p.zenith_tint * et;
  out_col *= tint * p.exposure_mul;

  if (!std::isfinite(out_col.x) || !std::isfinite(out_col.y) || !std::isfinite(out_col.z)) {
    return zero_float3();
  }
  return out_col;
}

static inline void pbs_hash_combine(uint64_t &h, const uint64_t v)
{
  h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
}

static inline void pbs_hash_float(uint64_t &h, const float f)
{
  uint32_t bits = 0;
  memcpy(&bits, &f, sizeof(bits));
  pbs_hash_combine(h, uint64_t(bits));
}

static PbsSkyParams pbs_collect_params(const blender::World *b_world,
                                       blender::Depsgraph &b_depsgraph,
                                       const bool is_viewport)
{
  PbsSkyParams p;
  const blender::WorldVisualEnv &ve = b_world->visual_env;
  p.coeffs = blender::BKE_world_pbs_compute_atm(ve);
  p.altitude = ve.pbs_altitude;
  p.sun_intensity = ve.pbs_sun_intensity;
  p.exposure_mul = powf(2.0f, ve.pbs_exposure);
  p.use_sun_disc = (ve.flags & blender::WO_VE_PBS_SUN_DISC) != 0;
  p.horizon_tint = make_float3(
      ve.pbs_horizon_tint[0], ve.pbs_horizon_tint[1], ve.pbs_horizon_tint[2]);
  p.zenith_tint = make_float3(ve.pbs_zenith_tint[0], ve.pbs_zenith_tint[1], ve.pbs_zenith_tint[2]);
  p.ground_color = make_float3(
      ve.pbs_ground_color[0], ve.pbs_ground_color[1], ve.pbs_ground_color[2]);
  p.color_sat = p.coeffs.color_sat;
  p.hz_x = p.coeffs.hz_x;
  p.hz_y = p.coeffs.hz_y;

  const int hide_flag = is_viewport ? blender::OB_HIDE_VIEWPORT : blender::OB_HIDE_RENDER;
  blender::DEGObjectIterSettings iter_settings = {};
  iter_settings.depsgraph = &b_depsgraph;
  iter_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
  blender::DEGObjectIterData iter_data = {};
  iter_data.settings = &iter_settings;
  iter_data.graph = iter_settings.depsgraph;
  iter_data.flag = int(iter_settings.flags);
  blender::BLI_Iterator iter = {};
  iter.valid = true;
  for (blender::DEG_iterator_objects_begin(&iter, &iter_data); iter.valid;
       blender::DEG_iterator_objects_next(&iter))
  {
    const blender::Object *ob = static_cast<const blender::Object *>(iter.current);
    if (ob == nullptr || ob->type != blender::OB_LAMP || ob->data == nullptr) {
      continue;
    }
    if ((ob->visibility_flag & hide_flag) != 0) {
      continue;
    }
    const blender::Light *la = blender::id_cast<const blender::Light *>(ob->data);
    if (la->type != blender::LA_SUN) {
      continue;
    }
    const float power = blender::BKE_light_power(*la);
    if (power <= 1e-5f) {
      continue;
    }
    const blender::float4x4 &m = ob->object_to_world();
    const float3 dir_raw = make_float3(m[2][0], m[2][1], m[2][2]);
    const float dir_len = len(dir_raw);
    if (dir_len < 1e-6f) {
      continue;
    }
    const blender::float3 lcol = blender::BKE_light_color(*la);
    const PbsSunData entry = {
        dir_raw / dir_len,
        power,
        make_float3(lcol.x, lcol.y, lcol.z),
        max(la->sun_angle * 0.5f, 0.002f),
    };
    if (p.sun_count < PBS_MAX_SUNS) {
      int pos = p.sun_count++;
      while (pos > 0 && p.suns[pos - 1].energy < entry.energy) {
        p.suns[pos] = p.suns[pos - 1];
        pos--;
      }
      p.suns[pos] = entry;
    }
    else if (entry.energy > p.suns[PBS_MAX_SUNS - 1].energy) {
      int pos = PBS_MAX_SUNS - 1;
      while (pos > 0 && p.suns[pos - 1].energy < entry.energy) {
        p.suns[pos] = p.suns[pos - 1];
        pos--;
      }
      p.suns[pos] = entry;
    }
  }
  blender::DEG_iterator_objects_end(&iter);

  uint64_t h = 0x517cc1b727220a95ULL;
  pbs_hash_float(h, p.coeffs.air_ext[0]);
  pbs_hash_float(h, p.coeffs.air_ext[1]);
  pbs_hash_float(h, p.coeffs.air_ext[2]);
  pbs_hash_float(h, p.coeffs.air_scat[0]);
  pbs_hash_float(h, p.coeffs.air_scat[1]);
  pbs_hash_float(h, p.coeffs.air_scat[2]);
  pbs_hash_float(h, p.coeffs.air_scale_h);
  pbs_hash_float(h, p.coeffs.aer_ext);
  pbs_hash_float(h, p.coeffs.aer_scat[0]);
  pbs_hash_float(h, p.coeffs.aer_scat[1]);
  pbs_hash_float(h, p.coeffs.aer_scat[2]);
  pbs_hash_float(h, p.coeffs.aer_scale_h);
  pbs_hash_float(h, p.coeffs.aer_anisotropy);
  pbs_hash_float(h, p.coeffs.ozone_ext[0]);
  pbs_hash_float(h, p.coeffs.ozone_ext[1]);
  pbs_hash_float(h, p.coeffs.ozone_ext[2]);
  pbs_hash_float(h, p.altitude);
  pbs_hash_float(h, p.sun_intensity);
  pbs_hash_float(h, p.exposure_mul);
  pbs_hash_float(h, p.color_sat);
  pbs_hash_float(h, p.hz_x);
  pbs_hash_float(h, p.hz_y);
  pbs_hash_combine(h, uint64_t(p.use_sun_disc));
  pbs_hash_float(h, p.horizon_tint.x);
  pbs_hash_float(h, p.horizon_tint.y);
  pbs_hash_float(h, p.horizon_tint.z);
  pbs_hash_float(h, p.zenith_tint.x);
  pbs_hash_float(h, p.zenith_tint.y);
  pbs_hash_float(h, p.zenith_tint.z);
  pbs_hash_float(h, p.ground_color.x);
  pbs_hash_float(h, p.ground_color.y);
  pbs_hash_float(h, p.ground_color.z);
  pbs_hash_combine(h, uint64_t(p.sun_count));
  for (int i = 0; i < p.sun_count; i++) {
    pbs_hash_float(h, p.suns[i].dir.x);
    pbs_hash_float(h, p.suns[i].dir.y);
    pbs_hash_float(h, p.suns[i].dir.z);
    pbs_hash_float(h, p.suns[i].energy);
    pbs_hash_float(h, p.suns[i].color.x);
    pbs_hash_float(h, p.suns[i].color.y);
    pbs_hash_float(h, p.suns[i].color.z);
    pbs_hash_float(h, p.suns[i].angular_radius);
  }
  p.hash = h;
  return p;
}

struct CopyableWorldVisualEnv {
  blender::WorldVisualEnv data{};

  CopyableWorldVisualEnv() = default;
  explicit CopyableWorldVisualEnv(const blender::WorldVisualEnv &src)
  {
    std::memcpy(&data, &src, sizeof(data));
  }
  CopyableWorldVisualEnv(const CopyableWorldVisualEnv &other)
  {
    std::memcpy(&data, &other.data, sizeof(data));
  }
  CopyableWorldVisualEnv &operator=(const CopyableWorldVisualEnv &other)
  {
    if (this != &other) {
      std::memcpy(&data, &other.data, sizeof(data));
    }
    return *this;
  }
};

struct PreppedCustomCloudLayer {
  blender::WorldCloudLayer data{};
  float lut_rg[32] = {};
  blender::ExpanseLayerTextures tex;

  PreppedCustomCloudLayer() = default;
  explicit PreppedCustomCloudLayer(const blender::WorldCloudLayer &src)
  {
    std::memcpy(&data, &src, sizeof(data));
    data.next = nullptr;
    data.prev = nullptr;
    data.density_curve = nullptr;
    data.coverage_curve = nullptr;
    data.plane_texture = nullptr;
    for (int i = 0; i < blender::WO_CLOUD_NOISE_SLOT_COUNT; i++) {
      data.noise_slots[i].image = nullptr;
    }
    blender::BKE_world_cloud_layer_build_height_lut(src, lut_rg);
    blender::BKE_world_expanse_layer_textures_acquire(src, false, tex);
  }
  PreppedCustomCloudLayer(const PreppedCustomCloudLayer &other)
  {
    std::memcpy(&data, &other.data, sizeof(data));
    std::memcpy(lut_rg, other.lut_rg, sizeof(lut_rg));
    tex = other.tex;
  }
  PreppedCustomCloudLayer &operator=(const PreppedCustomCloudLayer &other)
  {
    if (this != &other) {
      std::memcpy(&data, &other.data, sizeof(data));
      std::memcpy(lut_rg, other.lut_rg, sizeof(lut_rg));
      tex = other.tex;
    }
    return *this;
  }
};

struct ExpanseCloudRenderParams {
  CopyableWorldVisualEnv ve;
  bool use_pbs_sky = false;
  bool use_vol_clouds = false;
  bool base_clouds_on = false;
  PbsSkyParams pbs;
  float sun_dir[3] = {0.0f, 0.0f, 1.0f};
  float sun_color[3] = {0.0f, 0.0f, 0.0f};
  float sun_energy = 0.0f;
  float sky_ambient[3] = {0.35f, 0.48f, 0.72f};
  float time_sec = 0.0f;
  float cam_alt_m = 2.0f;
  uint64_t hash = 0;
  std::vector<PreppedCustomCloudLayer> custom_layers;
};

static ExpanseCloudRenderParams expanse_collect_params(const blender::World *b_world,
                                                       const blender::Scene *b_scene,
                                                       blender::Depsgraph &b_depsgraph,
                                                       bool is_viewport,
                                                       bool use_pbs_sky,
                                                       bool use_vol_clouds)
{
  ExpanseCloudRenderParams ep{};
  ep.ve = CopyableWorldVisualEnv(b_world->visual_env);
  ep.use_pbs_sky = use_pbs_sky;
  ep.use_vol_clouds = use_vol_clouds;
  ep.base_clouds_on = (b_world->visual_env.override_flags & blender::WO_VE_OV_VOL_CLOUDS) != 0 &&
                      (b_world->visual_env.flags & blender::WO_VE_EN_VOL_CLOUDS) != 0 &&
                      b_world->visual_env.vc_density > 1e-4f &&
                      b_world->visual_env.vc_coverage > 1e-3f;
  ep.pbs = pbs_collect_params(b_world, b_depsgraph, is_viewport);

  if (b_scene != nullptr) {
    const float fps = std::max(
        float(b_scene->r.frs_sec) / std::max(float(b_scene->r.frs_sec_base), 1e-4f), 1.0f);
    ep.time_sec = float(b_scene->r.cfra + b_scene->r.subframe) / fps;
  }
  ep.cam_alt_m = use_pbs_sky ? std::max(ep.ve.data.pbs_altitude, 2.0f) : 2.0f;

  if (ep.pbs.sun_count > 0) {
    const PbsSunData &s0 = ep.pbs.suns[0];
    ep.sun_dir[0] = s0.dir.x;
    ep.sun_dir[1] = s0.dir.y;
    ep.sun_dir[2] = s0.dir.z;
    ep.sun_energy = s0.energy;

    if (use_pbs_sky) {
      const PbsAtmosphere atm = pbs_make_atmosphere(ep.pbs);
      const float r0 = PBS_PLANET_RADIUS + max(ep.pbs.altitude, 100.0f) + 800.0f;
      const float ray_max = max(max(atm.air_scat.x, atm.air_scat.y), max(atm.air_scat.z, 1e-12f));
      const float3 ray_tint = atm.air_scat / ray_max;
      float3 sun_sum = zero_float3();
      float3 amb_sum = zero_float3();
      for (int li = 0; li < ep.pbs.sun_count; li++) {
        const PbsSunData &sd = ep.pbs.suns[li];
        const float3 base_c = sd.color * sd.energy;
        const float3 trans = pbs_sun_transmittance(atm, sd.dir.z, r0);
        sun_sum += base_c * trans;
        const float elev = clamp(sd.dir.z * 2.2f + 0.14f, 0.0f, 1.0f);
        const float3 cool_sky = make_float3(0.32f, 0.44f, 0.72f) * 0.35f + ray_tint * 0.65f;
        amb_sum += base_c * (cool_sky * 0.24f + trans * 0.03f) * elev;
      }
      const float3 sc = sun_sum * (0.32f * ep.pbs.exposure_mul);
      const float3 ac = amb_sum * (0.35f * ep.pbs.exposure_mul);
      ep.sun_color[0] = sc.x;
      ep.sun_color[1] = sc.y;
      ep.sun_color[2] = sc.z;
      ep.sun_energy = 1.0f; /* Already folded into sun_color. */
      ep.sky_ambient[0] = ac.x;
      ep.sky_ambient[1] = ac.y;
      ep.sky_ambient[2] = ac.z;
    }
    else {
      float3 sun_sum = zero_float3();
      float3 amb_sum = zero_float3();
      for (int li = 0; li < ep.pbs.sun_count; li++) {
        const float3 c = ep.pbs.suns[li].color * ep.pbs.suns[li].energy;
        sun_sum += c;
        amb_sum += c * 0.12f;
      }
      ep.sun_color[0] = sun_sum.x * 0.48f;
      ep.sun_color[1] = sun_sum.y * 0.48f;
      ep.sun_color[2] = sun_sum.z * 0.48f;
      ep.sun_energy = 1.0f;
      const float a_len = max(len(amb_sum) * 0.5f, 0.15f);
      ep.sky_ambient[0] = a_len;
      ep.sky_ambient[1] = a_len;
      ep.sky_ambient[2] = a_len;
    }
  }
  else {
    ep.sun_energy = 0.0f;
    if (use_pbs_sky) {
      ep.sky_ambient[0] = ep.sky_ambient[1] = ep.sky_ambient[2] = 0.0f;
    }
    else {
      ep.sky_ambient[0] = ep.sky_ambient[1] = ep.sky_ambient[2] = 0.45f;
    }
  }

  uint64_t h = use_pbs_sky ? ep.pbs.hash : 0x55AA33CC77EE1199ULL;
  if (use_vol_clouds) {
    uint64_t ch = blender::BKE_world_expanse_world_clouds_hash(
        *b_world, ep.sun_dir, ep.sun_color, ep.sun_energy, ep.time_sec, ep.cam_alt_m);
    pbs_hash_combine(h, ch);
    int n_cl = 0;
    for (const blender::WorldCloudLayer *l = static_cast<const blender::WorldCloudLayer *>(
             b_world->cloud_layers.first_);
         l != nullptr;
         l = l->next)
    {
      if (n_cl >= MAX_WORLD_CLOUD_LAYERS) {
        break;
      }
      if ((l->flags & blender::WO_CLOUD_LF_ENABLED) == 0 || l->density <= 1e-4f) {
        continue;
      }
      ep.custom_layers.emplace_back(*l);
      n_cl++;
    }
  }
  pbs_hash_combine(h, uint64_t(use_pbs_sky ? 1 : 0) | uint64_t(use_vol_clouds ? 2 : 0));
  ep.hash = h;
  return ep;
}

class ExpanseSkyCloudsImageLoader : public ImageLoader {
 public:
  explicit ExpanseSkyCloudsImageLoader(const ExpanseCloudRenderParams &params)
      : params_(params),
        width_(params.use_vol_clouds ? 2048 : 1024),
        height_(params.use_vol_clouds ? 1024 : 512)
  {
  }

  bool load_metadata(ImageMetaData &metadata,
                     const ImageLoaderParams & /*params*/,
                     Progress & /*progress*/) override
  {
    metadata.width = width_;
    metadata.height = height_;
    metadata.channels = 4;
    metadata.type = IMAGE_DATA_TYPE_FLOAT4;
    metadata.colorspace = u_colorspace_scene_linear;
    return true;
  }

  bool load_pixels(const ImageMetaData & /*metadata*/, void *pixels) override
  {
    float4 *out = static_cast<float4 *>(pixels);

    if (params_.use_vol_clouds) {
      if (params_.custom_layers.empty()) {
        blender::BKE_world_expanse_clouds_eval_envmap(params_.ve.data,
                                                      params_.sun_dir,
                                                      params_.sun_color,
                                                      params_.sun_energy,
                                                      params_.sky_ambient,
                                                      params_.time_sec,
                                                      params_.cam_alt_m,
                                                      params_.use_pbs_sky,
                                                      width_,
                                                      height_,
                                                      reinterpret_cast<float *>(out));
      }
      else {
        (void)blender::BKE_world_expanse_clouds_noise_get();
        float base_lut[32];
        if (params_.base_clouds_on) {
          blender::BKE_world_expanse_clouds_build_height_lut(params_.ve.data, base_lut);
        }
        const blender::WorldPbsAtmCoeffs atm = blender::BKE_world_pbs_compute_atm(params_.ve.data);
        const float ray_origin[3] = {0.0f, 0.0f, std::max(params_.cam_alt_m, 0.0f)};
        parallel_for(size_t(0), size_t(height_), [&](const size_t y) {
          struct RaySample {
            float rad[3];
            float T;
            float depth;
          };
          RaySample samples[MAX_WORLD_CLOUD_LAYERS + 1];
          const float v = (float(y) + 0.5f) / float(height_);
          const float theta = PBS_PI - PBS_PI * v;
          const float sin_t = sinf(theta);
          const float cos_t = cosf(theta);
          for (int x = 0; x < width_; x++) {
            const float u = (float(x) + 0.5f) / float(width_);
            const float phi = PBS_PI - 2.0f * PBS_PI * u;
            const float rd[3] = {sin_t * cosf(phi), sin_t * sinf(phi), cos_t};
            int n_samp = 0;
            if (params_.base_clouds_on) {
              RaySample &rs = samples[n_samp++];
              blender::BKE_world_expanse_clouds_eval_ray(params_.ve.data,
                                                         base_lut,
                                                         ray_origin,
                                                         rd,
                                                         params_.sun_dir,
                                                         params_.sun_color,
                                                         params_.sun_energy,
                                                         params_.sky_ambient,
                                                         params_.time_sec,
                                                         rs.rad,
                                                         &rs.T,
                                                         &rs.depth);
            }
            for (const PreppedCustomCloudLayer &prep : params_.custom_layers) {
              RaySample &rs = samples[n_samp++];
              blender::BKE_world_expanse_layer_eval_ray(prep.data,
                                                        prep.tex,
                                                        prep.lut_rg,
                                                        ray_origin,
                                                        rd,
                                                        params_.sun_dir,
                                                        params_.sun_color,
                                                        params_.sun_energy,
                                                        params_.sky_ambient,
                                                        params_.ve.data.pbs_ground_color,
                                                        params_.time_sec,
                                                        rs.rad,
                                                        &rs.T,
                                                        &rs.depth);
            }
            for (int i = 1; i < n_samp; i++) {
              RaySample key = samples[i];
              int j = i - 1;
              while (j >= 0 && samples[j].depth > key.depth) {
                samples[j + 1] = samples[j];
                j--;
              }
              samples[j + 1] = key;
            }
            float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f, acc_T = 1.0f, first_d = 1e7f;
            for (int i = 0; i < n_samp; i++) {
              if (samples[i].T < 0.9999f) {
                if (first_d > 1e6f) {
                  first_d = samples[i].depth;
                }
                acc_r += samples[i].rad[0] * acc_T;
                acc_g += samples[i].rad[1] * acc_T;
                acc_b += samples[i].rad[2] * acc_T;
                acc_T *= samples[i].T;
              }
            }
            if (params_.use_pbs_sky && acc_T < 0.9999f) {
              float ap_dist = std::min(first_d, 120000.0f);
              float ext_avg = (atm.air_ext[0] + atm.air_ext[1] + atm.air_ext[2]) * 0.3333f +
                              atm.aer_ext;
              float dy = rd[2] * ap_dist / std::max(atm.air_scale_h, 100.0f);
              float hf = (std::fabs(dy) < 1e-4f) ? (1.0f - 0.5f * dy) :
                                                   ((1.0f - std::exp(-dy)) / dy);
              float ap_T = std::exp(-ext_avg * ap_dist * std::clamp(hf, 0.0f, 1.0f) * 0.55f);
              float blend_in = (1.0f - ap_T) * (1.0f - acc_T);
              acc_r = acc_r * ap_T + params_.sky_ambient[0] * 0.65f * blend_in;
              acc_g = acc_g * ap_T + params_.sky_ambient[1] * 0.65f * blend_in;
              acc_b = acc_b * ap_T + params_.sky_ambient[2] * 0.65f * blend_in;
            }
            out[y * size_t(width_) + size_t(x)] = make_float4(
                std::isfinite(acc_r) ? std::max(acc_r, 0.0f) : 0.0f,
                std::isfinite(acc_g) ? std::max(acc_g, 0.0f) : 0.0f,
                std::isfinite(acc_b) ? std::max(acc_b, 0.0f) : 0.0f,
                std::isfinite(acc_T) ? clamp(acc_T, 0.0f, 1.0f) : 1.0f);
          }
        });
      }
    }

    if (params_.use_pbs_sky) {
      const PbsAtmosphere atm = pbs_make_atmosphere(params_.pbs);
      const bool composite_clouds = params_.use_vol_clouds;
      parallel_for(size_t(0), size_t(height_), [&](const size_t y) {
        const float v = (float(y) + 0.5f) / float(height_);
        const float theta = PBS_PI - PBS_PI * v;
        const float sin_t = sinf(theta);
        const float cos_t = cosf(theta);
        for (int x = 0; x < width_; x++) {
          const float u = (float(x) + 0.5f) / float(width_);
          const float phi = PBS_PI - 2.0f * PBS_PI * u;
          const float3 V = make_float3(sin_t * cosf(phi), sin_t * sinf(phi), cos_t);
          const float3 sky = pbs_eval_sky_dir(params_.pbs, atm, V);
          const size_t idx = y * size_t(width_) + size_t(x);
          if (composite_clouds) {
            const float4 c = out[idx];
            const float T = clamp(c.w, 0.0f, 1.0f);
            out[idx] = make_float4(sky.x * T + c.x, sky.y * T + c.y, sky.z * T + c.z, T);
          }
          else {
            out[idx] = make_float4(sky.x, sky.y, sky.z, 1.0f);
          }
        }
      });
    }
    return true;
  }

  string name() const override
  {
    return params_.use_vol_clouds ? "VE_ExpanseSkyClouds" : "VE_PhysicallyBasedSky";
  }

  bool equals(const ImageLoader &other) const override
  {
    const auto *o = dynamic_cast<const ExpanseSkyCloudsImageLoader *>(&other);
    return o != nullptr && o->params_.hash == params_.hash;
  }

 private:
  ExpanseCloudRenderParams params_;
  int width_;
  int height_;
};

class ExpanseCloudShadowImageLoader : public ImageLoader {
 public:
  static constexpr int kRes = 512;

  ExpanseCloudShadowImageLoader(std::vector<float> &&trans, uint64_t hash)
      : trans_(std::move(trans)), hash_(hash)
  {
  }

  bool load_metadata(ImageMetaData &metadata,
                     const ImageLoaderParams & /*params*/,
                     Progress & /*progress*/) override
  {
    metadata.width = kRes;
    metadata.height = kRes;
    metadata.channels = 4;
    metadata.type = IMAGE_DATA_TYPE_FLOAT4;
    metadata.colorspace = u_colorspace_scene_linear;
    return true;
  }

  bool load_pixels(const ImageMetaData & /*metadata*/, void *pixels) override
  {
    float4 *out = static_cast<float4 *>(pixels);
    const size_t n = size_t(kRes) * kRes;
    for (size_t i = 0; i < n; i++) {
      const float t = (i < trans_.size()) ? clamp(trans_[i], 0.0f, 1.0f) : 1.0f;
      out[i] = make_float4(t, t, t, 1.0f);
    }
    return true;
  }

  string name() const override
  {
    return "VE_ExpanseCloudShadow";
  }

  bool equals(const ImageLoader &other) const override
  {
    const auto *o = dynamic_cast<const ExpanseCloudShadowImageLoader *>(&other);
    return o != nullptr && o->hash_ == hash_;
  }

 private:
  std::vector<float> trans_;
  uint64_t hash_;
};

static uint64_t g_last_cycles_pbs_hash = 0;

}  // namespace

/* Sync World */

void BlenderSync::sync_world(blender::Depsgraph &b_depsgraph,
                             blender::bScreen *b_screen,
                             blender::View3D *b_v3d,
                             bool update_all,
                             bool update_time)
{
  Background *background = scene->background;
  Integrator *integrator = scene->integrator;
  blender::PointerRNA scene_rna_ptr = RNA_id_pointer_create(&b_scene->id);
  blender::PointerRNA cscene = RNA_pointer_get(&scene_rna_ptr, "cycles");

  blender::World *b_world = view_layer.world_override ? view_layer.world_override : b_scene->world;

  const BlenderViewportParameters new_viewport_parameters(b_screen, b_v3d, use_developer_ui);

  Shader *shader = scene->default_background;

  const bool use_pbs_sky = new_viewport_parameters.use_scene_world && b_world != nullptr &&
                           (b_world->visual_env.override_flags & blender::WO_VE_OV_VISUAL_ENV) !=
                               0 &&
                           (b_world->visual_env.flags & blender::WO_VE_EN_VISUAL_ENV) != 0 &&
                           b_world->visual_env.sky_type == blender::WO_VE_SKY_PHYSICALLY_BASED;
  const bool use_vol_clouds = new_viewport_parameters.use_scene_world &&
                              blender::BKE_world_expanse_has_any_clouds(b_world);

  ExpanseCloudRenderParams expanse_params;
  bool pbs_changed = false;
  if (use_pbs_sky || use_vol_clouds) {
    const bool is_viewport = (b_v3d != nullptr);
    expanse_params = expanse_collect_params(
        b_world, b_scene, b_depsgraph, is_viewport, use_pbs_sky, use_vol_clouds);
    if (expanse_params.hash != g_last_cycles_pbs_hash) {
      pbs_changed = true;
      g_last_cycles_pbs_hash = expanse_params.hash;
    }
  }
  else if (g_last_cycles_pbs_hash != 0) {
    pbs_changed = true;
    g_last_cycles_pbs_hash = 0;
  }

  if (world_recalc || update_all || pbs_changed || b_world != world_map ||
      viewport_parameters.shader_modified(new_viewport_parameters) ||
      scene_attr_needs_recalc(shader, b_depsgraph) || (shader->has_time_dependency && update_time))
  {
    unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();

    /* create nodes */
    if (use_pbs_sky) {
      const PbsSkyParams &pbs_params = expanse_params.pbs;
      BackgroundNode *bg = graph->create_node<BackgroundNode>();
      ShaderNode *out = graph->output();
      if (pbs_params.sun_count <= 0) {
        bg->set_color(zero_float3());
        bg->set_strength(0.0f);
        graph->connect(bg->output("Background"), out->input("Surface"));
      }
      else {
        TextureCoordinateNode *tex_coord = graph->create_node<TextureCoordinateNode>();
        EnvironmentTextureNode *env = graph->create_node<EnvironmentTextureNode>();
        env->set_interpolation(INTERPOLATION_LINEAR);
        env->set_projection(NODE_ENVIRONMENT_EQUIRECTANGULAR);
        env->set_colorspace(u_colorspace_scene_linear);
        env->set_alpha_type(IMAGE_ALPHA_CHANNEL_PACKED);
        env->handle = scene->image_manager->add_image(
            make_unique<ExpanseSkyCloudsImageLoader>(expanse_params), env->image_params(), true);
        graph->connect(tex_coord->output("Generated"), env->input("Vector"));

        ShaderOutput *final_color = env->output("Color");

        /* Razor-sharp procedural solar discs & coronas strictly on Camera rays (prevents
         * double-sun energy and fireflies in Cycles GI while matching EEVEE 1-to-1).
         * Multiplied by env Alpha (Expanse cloud transmittance) so clouds occlude the sun disc! */
        if (pbs_params.use_sun_disc && pbs_params.sun_intensity > 0.0f) {
          const PbsAtmosphere atm = pbs_make_atmosphere(pbs_params);
          const float r0 = PBS_PLANET_RADIUS + max(pbs_params.altitude, 1.0f);
          LightPathNode *lp = graph->create_node<LightPathNode>();
          ShaderOutput *disc_sum = nullptr;

          for (int li = 0; li < pbs_params.sun_count; li++) {
            const PbsSunData &sd = pbs_params.suns[li];
            if (sd.dir.z < pbs_cos_horizon(r0)) {
              continue;
            }
            const float3 trans = pbs_sun_transmittance(atm, sd.dir.z, r0);
            const float hor_angle = acosf(clamp(pbs_cos_horizon(r0), -1.0f, 1.0f));
            const float chi_angle = acosf(clamp(sd.dir.z, -1.0f, 1.0f));
            const float nrm_angle = clamp((hor_angle - chi_angle) / max(hor_angle, 1e-4f),
                                          0.0f,
                                          1.0f);
            const float et = clamp(
                expf(pbs_params.hz_x * nrm_angle) * pbs_params.hz_y - pbs_params.hz_y, 0.0f, 1.0f);
            const float3 tint = pbs_params.horizon_tint * (1.0f - et) +
                                pbs_params.zenith_tint * et;
            const float3 sun_col = sd.color * sd.energy * trans * tint * pbs_params.exposure_mul;
            const float ang_rad = max(sd.angular_radius, 0.002f);
            const float cos_inner = cosf(ang_rad);
            const float cos_outer = cosf(ang_rad * 4.0f);

            VectorMathNode *dot_n = graph->create_node<VectorMathNode>();
            dot_n->set_math_type(NODE_VECTOR_MATH_DOT_PRODUCT);
            dot_n->set_vector2(sd.dir);
            graph->connect(tex_coord->output("Generated"), dot_n->input("Vector1"));

            MathNode *is_disc = graph->create_node<MathNode>();
            is_disc->set_math_type(NODE_MATH_GREATER_THAN);
            is_disc->set_value2(cos_inner);
            graph->connect(dot_n->output("Value"), is_disc->input("Value1"));

            MapRangeNode *corona_r = graph->create_node<MapRangeNode>();
            corona_r->set_clamp(true);
            corona_r->set_range_type(NODE_MAP_RANGE_LINEAR);
            corona_r->set_from_min(cos_outer);
            corona_r->set_from_max(cos_inner);
            corona_r->set_to_min(0.0f);
            corona_r->set_to_max(1.0f);
            graph->connect(dot_n->output("Value"), corona_r->input("Value"));

            MathNode *corona_pow = graph->create_node<MathNode>();
            corona_pow->set_math_type(NODE_MATH_POWER);
            corona_pow->set_value2(3.0f);
            graph->connect(corona_r->output("Result"), corona_pow->input("Value1"));

            /* Combine: disc ? 35*col : 4*w^3*col */
            MathNode *weight_mul = graph->create_node<MathNode>();
            weight_mul->set_math_type(NODE_MATH_MULTIPLY);
            weight_mul->set_value2(pbs_params.sun_intensity * 4.0f);
            graph->connect(corona_pow->output("Value"), weight_mul->input("Value1"));

            MathNode *disc_mul = graph->create_node<MathNode>();
            disc_mul->set_math_type(NODE_MATH_MULTIPLY);
            disc_mul->set_value2(pbs_params.sun_intensity * 35.0f);
            graph->connect(is_disc->output("Value"), disc_mul->input("Value1"));

            MathNode *w_max = graph->create_node<MathNode>();
            w_max->set_math_type(NODE_MATH_MAXIMUM);
            graph->connect(weight_mul->output("Value"), w_max->input("Value1"));
            graph->connect(disc_mul->output("Value"), w_max->input("Value2"));

            MixNode *col_mul = graph->create_node<MixNode>();
            col_mul->set_mix_type(NODE_MIX_MUL);
            col_mul->set_fac(1.0f);
            col_mul->set_color1(sun_col);
            graph->connect(w_max->output("Value"), col_mul->input("Color2"));

            if (disc_sum == nullptr) {
              disc_sum = col_mul->output("Color");
            }
            else {
              MixNode *add_n = graph->create_node<MixNode>();
              add_n->set_mix_type(NODE_MIX_ADD);
              add_n->set_fac(1.0f);
              graph->connect(disc_sum, add_n->input("Color1"));
              graph->connect(col_mul->output("Color"), add_n->input("Color2"));
              disc_sum = add_n->output("Color");
            }
          }

          if (disc_sum != nullptr) {
            if (use_vol_clouds) {
              MixNode *cloud_occ = graph->create_node<MixNode>();
              cloud_occ->set_mix_type(NODE_MIX_MUL);
              cloud_occ->set_fac(1.0f);
              graph->connect(disc_sum, cloud_occ->input("Color1"));
              graph->connect(env->output("Alpha"), cloud_occ->input("Color2"));
              disc_sum = cloud_occ->output("Color");
            }
            MixNode *cam_add = graph->create_node<MixNode>();
            cam_add->set_mix_type(NODE_MIX_ADD);
            graph->connect(lp->output("Is Camera Ray"), cam_add->input("Fac"));
            graph->connect(final_color, cam_add->input("Color1"));
            graph->connect(disc_sum, cam_add->input("Color2"));
            final_color = cam_add->output("Color");
          }
        }

        bg->set_strength(1.0f);
        graph->connect(final_color, bg->input("Color"));
        graph->connect(bg->output("Background"), out->input("Surface"));
      }
    }
    else if (new_viewport_parameters.use_scene_world && b_world && b_world->nodetree) {
      add_nodes(scene, *b_engine, *b_data, *b_scene, b_depsgraph, graph.get(), *b_world->nodetree);

      if (use_vol_clouds) {
        /* Composite Expanse Volumetric Clouds over arbitrary Custom Sky / HDRI node tree:
         * out_surface = custom_surface * cloud_T + Background(cloud_inscatter). */
        ShaderInput *surf_in = graph->output()->input("Surface");
        ShaderOutput *custom_surf = surf_in ? surf_in->link : nullptr;
        if (custom_surf != nullptr) {
          graph->disconnect(surf_in);
          TextureCoordinateNode *tex_coord = graph->create_node<TextureCoordinateNode>();
          EnvironmentTextureNode *env = graph->create_node<EnvironmentTextureNode>();
          env->set_interpolation(INTERPOLATION_LINEAR);
          env->set_projection(NODE_ENVIRONMENT_EQUIRECTANGULAR);
          env->set_colorspace(u_colorspace_scene_linear);
          env->set_alpha_type(IMAGE_ALPHA_CHANNEL_PACKED);
          env->handle = scene->image_manager->add_image(
              make_unique<ExpanseSkyCloudsImageLoader>(expanse_params), env->image_params(), true);
          graph->connect(tex_coord->output("Generated"), env->input("Vector"));

          MathNode *one_minus_t = graph->create_node<MathNode>();
          one_minus_t->set_math_type(NODE_MATH_SUBTRACT);
          one_minus_t->set_use_clamp(true);
          one_minus_t->set_value1(1.0f);
          graph->connect(env->output("Alpha"), one_minus_t->input("Value2"));

          MixClosureNode *atten_custom = graph->create_node<MixClosureNode>();
          graph->connect(one_minus_t->output("Value"), atten_custom->input("Fac"));
          graph->connect(custom_surf, atten_custom->input("Closure1"));

          BackgroundNode *cloud_bg = graph->create_node<BackgroundNode>();
          cloud_bg->set_strength(1.0f);
          graph->connect(env->output("Color"), cloud_bg->input("Color"));

          AddClosureNode *add_cl = graph->create_node<AddClosureNode>();
          graph->connect(atten_custom->output("Closure"), add_cl->input("Closure1"));
          graph->connect(cloud_bg->output("Background"), add_cl->input("Closure2"));
          graph->connect(add_cl->output("Closure"), surf_in);
        }
      }

      /* volume */
      blender::PointerRNA world_rna_ptr = RNA_id_pointer_create(&b_world->id);
      blender::PointerRNA cworld = RNA_pointer_get(&world_rna_ptr, "cycles");
      shader->set_volume_sampling_method(get_volume_sampling(cworld));
      shader->set_volume_interpolation_method(get_volume_interpolation(cworld));
      shader->set_volume_step_rate(get_float(cworld, "volume_step_size"));
    }
    else if (new_viewport_parameters.use_scene_world && b_world) {
      BackgroundNode *background = graph->create_node<BackgroundNode>();
      background->set_color(make_float3(b_world->horr, b_world->horg, b_world->horb));

      ShaderNode *out = graph->output();
      graph->connect(background->output("Background"), out->input("Surface"));
    }
    else if (!new_viewport_parameters.use_scene_world) {
      float3 world_color;
      if (b_world) {
        world_color = make_float3(b_world->horr, b_world->horg, b_world->horb);
      }
      else {
        world_color = zero_float3();
      }

      BackgroundNode *background = graph->create_node<BackgroundNode>();
      LightPathNode *light_path = graph->create_node<LightPathNode>();

      MixNode *mix_scene_with_background = graph->create_node<MixNode>();
      mix_scene_with_background->set_color2(world_color);

      EnvironmentTextureNode *texture_environment = graph->create_node<EnvironmentTextureNode>();
      texture_environment->set_tex_mapping_type(TextureMapping::VECTOR);
      float3 rotation_z = texture_environment->get_tex_mapping_rotation();
      rotation_z[2] = new_viewport_parameters.studiolight_rotate_z;
      texture_environment->set_tex_mapping_rotation(rotation_z);
      texture_environment->set_filename(new_viewport_parameters.studiolight_path);

      MixNode *mix_intensity = graph->create_node<MixNode>();
      mix_intensity->set_mix_type(NODE_MIX_MUL);
      mix_intensity->set_fac(1.0f);
      mix_intensity->set_color2(make_float3(new_viewport_parameters.studiolight_intensity,
                                            new_viewport_parameters.studiolight_intensity,
                                            new_viewport_parameters.studiolight_intensity));

      TextureCoordinateNode *texture_coordinate = graph->create_node<TextureCoordinateNode>();

      MixNode *mix_background_with_environment = graph->create_node<MixNode>();
      mix_background_with_environment->set_fac(
          new_viewport_parameters.studiolight_background_alpha);
      mix_background_with_environment->set_color1(world_color);

      ShaderNode *out = graph->output();

      graph->connect(texture_coordinate->output("Generated"),
                     texture_environment->input("Vector"));
      graph->connect(texture_environment->output("Color"), mix_intensity->input("Color1"));
      graph->connect(light_path->output("Is Camera Ray"), mix_scene_with_background->input("Fac"));
      graph->connect(mix_intensity->output("Color"), mix_scene_with_background->input("Color1"));
      graph->connect(mix_intensity->output("Color"),
                     mix_background_with_environment->input("Color2"));
      graph->connect(mix_background_with_environment->output("Color"),
                     mix_scene_with_background->input("Color2"));
      graph->connect(mix_scene_with_background->output("Color"), background->input("Color"));
      graph->connect(background->output("Background"), out->input("Surface"));
    }

    /* Visibility */
    if (b_world) {
      blender::PointerRNA world_rna_ptr = RNA_id_pointer_create(&b_world->id);
      blender::PointerRNA cvisibility = RNA_pointer_get(&world_rna_ptr, "cycles_visibility");
      PathRayVisibility visibility = PATH_RAY_VISIBILITY_NONE;

      visibility |= get_boolean(cvisibility, "camera") ? PATH_RAY_VISIBILITY_CAMERA :
                                                         PATH_RAY_VISIBILITY_NONE;
      visibility |= get_boolean(cvisibility, "diffuse") ? PATH_RAY_VISIBILITY_DIFFUSE :
                                                          PATH_RAY_VISIBILITY_NONE;
      visibility |= get_boolean(cvisibility, "glossy") ? PATH_RAY_VISIBILITY_GLOSSY :
                                                         PATH_RAY_VISIBILITY_NONE;
      visibility |= get_boolean(cvisibility, "transmission") ? PATH_RAY_VISIBILITY_TRANSMIT :
                                                               PATH_RAY_VISIBILITY_NONE;
      visibility |= get_boolean(cvisibility, "scatter") ? PATH_RAY_VISIBILITY_VOLUME_SCATTER :
                                                          PATH_RAY_VISIBILITY_NONE;

      background->set_visibility(visibility);
    }

    resolve_view_layer_attributes(shader, graph.get(), b_depsgraph);

    shader->set_graph(std::move(graph));
    shader->tag_update(scene);
  }

  /* Fast GI */
  if (b_world) {
    enum { FAST_GI_METHOD_REPLACE = 0, FAST_GI_METHOD_ADD = 1, FAST_GI_METHOD_NUM };

    const bool use_fast_gi = get_boolean(cscene, "use_fast_gi");
    if (use_fast_gi) {
      const int fast_gi_method = get_enum(
          cscene, "fast_gi_method", FAST_GI_METHOD_NUM, FAST_GI_METHOD_REPLACE);
      integrator->set_ao_factor((fast_gi_method == FAST_GI_METHOD_REPLACE) ? b_world->aoenergy :
                                                                             0.0f);
      integrator->set_ao_additive_factor(
          (fast_gi_method == FAST_GI_METHOD_ADD) ? b_world->aoenergy : 0.0f);
    }
    else {
      integrator->set_ao_factor(0.0f);
      integrator->set_ao_additive_factor(0.0f);
    }

    integrator->set_ao_distance(b_world->aodist);
  }
  else {
    integrator->set_ao_factor(0.0f);
    integrator->set_ao_additive_factor(0.0f);
    integrator->set_ao_distance(10.0f);
  }

  background->set_transparent((b_scene->r.alphamode & blender::R_ALPHAPREMUL) != 0);

  if (background->get_transparent()) {
    background->set_transparent_glass(get_boolean(cscene, "film_transparent_glass"));
    background->set_transparent_roughness_threshold(
        get_float(cscene, "film_transparent_roughness"));
  }
  else {
    background->set_transparent_glass(false);
    background->set_transparent_roughness_threshold(0.0f);
  }

  background->set_use_shader(view_layer.use_background_shader ||
                             viewport_parameters.use_custom_shader());

  background->set_lightgroup(
      ustring((b_world && b_world->lightgroup) ? b_world->lightgroup->name : ""));

  background->tag_update(scene);
}

/* Sync Lights */

void BlenderSync::sync_lights(blender::Depsgraph &b_depsgraph, bool update_all, bool update_time)
{
  shader_map.set_default(scene->default_light);

  blender::DEGIDIterData data{};
  data.graph = &b_depsgraph;
  ITER_BEGIN (blender::DEG_iterator_ids_begin,
              blender::DEG_iterator_ids_next,
              blender::DEG_iterator_ids_end,
              &data,
              blender::ID *,
              b_id)
  {
    if (b_id->id_type() != blender::ID_LA) {
      continue;
    }

    blender::Light &b_light = blender::id_cast<blender::Light &>(*b_id);
    Shader *shader;

    /* test if we need to sync */
    if (shader_map.add_or_update(&shader, &b_light.id) || update_all ||
        scene_attr_needs_recalc(shader, b_depsgraph) ||
        (shader->has_time_dependency && update_time))
    {
      unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();

      /* create nodes */
      if (b_light.nodetree) {
        shader->name = BKE_id_name(b_light.id);

        add_nodes(
            scene, *b_engine, *b_data, *b_scene, b_depsgraph, graph.get(), *b_light.nodetree);
      }
      else {
        EmissionNode *emission = graph->create_node<EmissionNode>();
        emission->set_color(one_float3());
        emission->set_strength(1.0f);

        ShaderNode *out = graph->output();
        graph->connect(emission->output("Emission"), out->input("Surface"));
      }

      resolve_view_layer_attributes(shader, graph.get(), b_depsgraph);

      shader->set_graph(std::move(graph));
      shader->tag_update(scene);
    }
  }
  ITER_END;
}

void BlenderSync::sync_shaders(blender::Depsgraph &b_depsgraph,
                               blender::bScreen *b_screen,
                               blender::View3D *b_v3d,
                               bool update_all,
                               bool update_time)
{
  shader_map.pre_sync();

  sync_world(b_depsgraph, b_screen, b_v3d, update_all, update_time);
  sync_lights(b_depsgraph, update_all, update_time);
  sync_materials(b_depsgraph, update_all, update_time);
}

void BlenderSync::sync_cloud_shadow_gobo(blender::Depsgraph &b_depsgraph, blender::View3D *b_v3d)
{
  blender::World *b_world = view_layer.world_override ? view_layer.world_override : b_scene->world;
  bool active = false;
  PbsSkyParams pbs;
  if (b_world != nullptr && blender::BKE_world_expanse_has_any_cloud_shadows(b_world)) {
    pbs = pbs_collect_params(b_world, b_depsgraph, b_v3d != nullptr);
    active = (pbs.sun_count > 0 && pbs.suns[0].dir.z > 0.03f);
  }

  if (!active) {
    if (cloud_shadow_obj_ != nullptr) {
      scene->delete_node(cloud_shadow_obj_);
      cloud_shadow_obj_ = nullptr;
    }
    if (cloud_shadow_mesh_ != nullptr) {
      scene->delete_node(cloud_shadow_mesh_);
      cloud_shadow_mesh_ = nullptr;
    }
    if (cloud_shadow_shader_ != nullptr) {
      scene->delete_node(cloud_shadow_shader_);
      cloud_shadow_shader_ = nullptr;
    }
    last_cloud_shadow_hash_ = 0;
    return;
  }

  const float fps = std::max(
      float(b_scene->r.frs_sec) / std::max(float(b_scene->r.frs_sec_base), 1e-4f), 1.0f);
  const float time_sec = float(b_scene->r.cfra + b_scene->r.subframe) / fps;
  const float sun_dir[3] = {pbs.suns[0].dir.x, pbs.suns[0].dir.y, pbs.suns[0].dir.z};
  const float zero_col[3] = {1.0f, 1.0f, 1.0f};
  const float center_xy[2] = {0.0f, 0.0f};

  uint64_t sh_hash = blender::BKE_world_expanse_world_clouds_hash(
      *b_world, sun_dir, zero_col, 1.0f, time_sec, 0.0f);
  if (cloud_shadow_obj_ != nullptr && sh_hash == last_cloud_shadow_hash_) {
    return;
  }
  last_cloud_shadow_hash_ = sh_hash;

  std::vector<float> trans(
      size_t(ExpanseCloudShadowImageLoader::kRes) * ExpanseCloudShadowImageLoader::kRes, 1.0f);
  blender::BKE_world_expanse_world_eval_shadow_map(
      *b_world, sun_dir, center_xy, time_sec, ExpanseCloudShadowImageLoader::kRes, trans.data());

  if (cloud_shadow_shader_ == nullptr) {
    cloud_shadow_shader_ = scene->create_node<Shader>();
    cloud_shadow_shader_->name = "VE_ExpanseCloudShadowGobo";
  }
  {
    unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
    TextureCoordinateNode *tc = graph->create_node<TextureCoordinateNode>();
    ImageTextureNode *img = graph->create_node<ImageTextureNode>();
    img->set_interpolation(INTERPOLATION_LINEAR);
    img->set_extension(EXTENSION_EXTEND);
    img->set_colorspace(u_colorspace_scene_linear);
    img->set_alpha_type(IMAGE_ALPHA_CHANNEL_PACKED);
    img->handle = scene->image_manager->add_image(
        make_unique<ExpanseCloudShadowImageLoader>(std::move(trans), sh_hash),
        img->image_params(),
        true);
    TransparentBsdfNode *transp = graph->create_node<TransparentBsdfNode>();
    graph->connect(tc->output("UV"), img->input("Vector"));
    graph->connect(img->output("Color"), transp->input("Color"));
    graph->connect(transp->output("BSDF"), graph->output()->input("Surface"));
    cloud_shadow_shader_->set_graph(std::move(graph));
    cloud_shadow_shader_->tag_update(scene);
  }

  if (cloud_shadow_mesh_ == nullptr) {
    cloud_shadow_mesh_ = scene->create_node<Mesh>();
    cloud_shadow_mesh_->name = "VE_ExpanseCloudShadowQuad";
  }
  {
    cloud_shadow_mesh_->clear(false);
    array<Node *> used_shaders;
    used_shaders.push_back_slow(cloud_shadow_shader_);
    cloud_shadow_mesh_->set_used_shaders(used_shaders);
    cloud_shadow_mesh_->resize_mesh(4, 2);

    float right_a[3], up_a[3];
    blender::BKE_world_expanse_clouds_shadow_basis(sun_dir, right_a, up_a);
    const float3 L = make_float3(sun_dir[0], sun_dir[1], sun_dir[2]);
    const float3 R = make_float3(right_a[0], right_a[1], right_a[2]);
    const float3 U = make_float3(up_a[0], up_a[1], up_a[2]);
    const float half_ext = blender::EXPANSE_SHADOW_WORLD_EXTENT_M * 0.5f;
    /* Place 5km up along sun direction so all scene geometry & local lights lie safely below. */
    const float3 Q0 = L * 5000.0f;

    Attribute *attr_P = cloud_shadow_mesh_->attributes.add(ATTR_STD_POSITION);
    attr_P->resize(4);
    packed_float3 *verts = attr_P->data_for_write<packed_float3>();
    verts[0] = Q0 - R * half_ext - U * half_ext;
    verts[1] = Q0 + R * half_ext - U * half_ext;
    verts[2] = Q0 + R * half_ext + U * half_ext;
    verts[3] = Q0 - R * half_ext + U * half_ext;

    int *tris = cloud_shadow_mesh_->get_triangles().data();
    tris[0] = 0; tris[1] = 1; tris[2] = 2;
    tris[3] = 0; tris[4] = 2; tris[5] = 3;

    int *sh = cloud_shadow_mesh_->get_shader().data();
    sh[0] = 0; sh[1] = 0;
    bool *sm = cloud_shadow_mesh_->get_smooth().data();
    sm[0] = false; sm[1] = false;

    Attribute *attr_uv = cloud_shadow_mesh_->attributes.add(ATTR_STD_UV);
    float2 *uvs = attr_uv->data_for_write<float2>();
    uvs[0] = make_float2(0.0f, 0.0f);
    uvs[1] = make_float2(1.0f, 0.0f);
    uvs[2] = make_float2(1.0f, 1.0f);
    uvs[3] = make_float2(0.0f, 0.0f);
    uvs[4] = make_float2(1.0f, 1.0f);
    uvs[5] = make_float2(0.0f, 1.0f);

    cloud_shadow_mesh_->tag_position_modified();
    cloud_shadow_mesh_->tag_triangles_modified();
    cloud_shadow_mesh_->tag_shader_modified();
    cloud_shadow_mesh_->tag_smooth_modified();
    cloud_shadow_mesh_->tag_update(scene, true);
  }

  if (cloud_shadow_obj_ == nullptr) {
    cloud_shadow_obj_ = scene->create_node<Object>();
    cloud_shadow_obj_->name = "VE_ExpanseCloudShadowObj";
  }
  cloud_shadow_obj_->set_geometry(cloud_shadow_mesh_);
  cloud_shadow_obj_->set_tfm(transform_identity());
  /* Shadow-ray-only visibility: invisible to camera/diffuse/glossy/transmission/volume! */
  cloud_shadow_obj_->set_visibility(PATH_RAY_VISIBILITY_SHADOW);
  cloud_shadow_obj_->set_is_shadow_catcher(false);
  cloud_shadow_obj_->tag_update(scene);
}

CCL_NAMESPACE_END
