#include "editor/bone_cloth_3d_gizmo_plugin.h"

#include "bone_cloth_simulator_3d.h"
#include "collision/bone_cloth_collision_3d.h"
#include "collision/bone_cloth_collision_box_3d.h"
#include "collision/bone_cloth_collision_capsule_3d.h"
#include "collision/bone_cloth_collision_plane_3d.h"
#include "collision/bone_cloth_collision_sphere_3d.h"
#include "collision/bone_cloth_collision_tapered_capsule_3d.h"
#include "editor/bone_cloth_mesh_painter.h"

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/editor_interface.hpp>
#include <godot_cpp/classes/editor_selection.hpp>
#include <godot_cpp/classes/editor_settings.hpp>
#include <godot_cpp/classes/editor_undo_redo_manager.hpp>
#include <godot_cpp/classes/geometry3d.hpp>
#include <godot_cpp/classes/input.hpp>
#include <godot_cpp/classes/shader.hpp>
#include <godot_cpp/classes/standard_material3d.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/classes/theme.hpp>
#include <godot_cpp/core/class_db.hpp>

using namespace godot;

static constexpr float MIN_SIZE = 0.001f;
static constexpr float HIDDEN_POINT_OPACITY = 0.3f;

bool is_bone_cloth_shown(BoneClothShow p_show) {
	return EditorInterface::get_singleton()->get_editor_settings()->get_project_metadata("bone_cloth", BONE_CLOTH_SHOW[p_show].key, BONE_CLOTH_SHOW[p_show].shown);
}

static void add_arc(PackedVector3Array &r_lines, const Vector3 &p_center, const Vector3 &p_axis_x, const Vector3 &p_axis_y, float p_radius, float p_from, float p_to) {
	static constexpr float STEP_ANGLE = (float)Math::TAU / 16.0f;

	if (p_radius < CMP_EPSILON || p_to - p_from < CMP_EPSILON) {
		return;
	}
	int steps = MAX(1, (int)Math::ceil((p_to - p_from) / STEP_ANGLE - 0.001f));
	steps += steps % 2;
	const float step = (p_to - p_from) / steps;
	for (int i = 0; i < steps; i++) {
		const float from = p_from + step * i;
		const float to = from + step;
		r_lines.push_back(p_center + (p_axis_x * Math::cos(from) + p_axis_y * Math::sin(from)) * p_radius);
		r_lines.push_back(p_center + (p_axis_x * Math::cos(to) + p_axis_y * Math::sin(to)) * p_radius);
	}
}

static void add_sphere(PackedVector3Array &r_lines, const Vector3 &p_center, float p_radius) {
	add_arc(r_lines, p_center, Vector3(1, 0, 0), Vector3(0, 1, 0), p_radius, 0.0f, Math::TAU);
	add_arc(r_lines, p_center, Vector3(0, 1, 0), Vector3(0, 0, 1), p_radius, 0.0f, Math::TAU);
	add_arc(r_lines, p_center, Vector3(0, 0, 1), Vector3(1, 0, 0), p_radius, 0.0f, Math::TAU);
}

static void add_box(PackedVector3Array &r_lines, const Vector3 &p_size) {
	const AABB box(-p_size * 0.5f, p_size);
	for (int i = 0; i < 12; i++) {
		Vector3 from;
		Vector3 to;
		box.get_edge(i, from, to);
		r_lines.push_back(from);
		r_lines.push_back(to);
	}
}

static void add_tapered_capsule(PackedVector3Array &r_lines, float p_top_radius, float p_bottom_radius, float p_height) {
	const Vector3 up(0, 1, 0);
	const Vector3 top_center = up * (p_height * 0.5f - p_top_radius);
	const Vector3 bottom_center = up * (p_bottom_radius - p_height * 0.5f);

	const float distance = top_center.y - bottom_center.y;
	const float slope = distance > CMP_EPSILON ? Math::asin((p_bottom_radius - p_top_radius) / distance) : 0.0f;
	const float side_cos = Math::cos(slope);
	const float side_sin = Math::sin(slope);

	const Vector3 sides[2] = { Vector3(1, 0, 0), Vector3(0, 0, 1) };
	for (const Vector3 &side : sides) {
		add_arc(r_lines, top_center, side, up, p_top_radius, slope, (float)Math::PI - slope);
		add_arc(r_lines, bottom_center, side, up, p_bottom_radius, (float)Math::PI - slope, (float)Math::TAU + slope);
	}

	if (side_cos < CMP_EPSILON) {
		return;
	}
	add_arc(r_lines, top_center + up * (p_top_radius * side_sin), Vector3(0, 0, 1), Vector3(1, 0, 0), p_top_radius * side_cos, 0.0f, Math::TAU);
	add_arc(r_lines, bottom_center + up * (p_bottom_radius * side_sin), Vector3(0, 0, 1), Vector3(1, 0, 0), p_bottom_radius * side_cos, 0.0f, Math::TAU);

	const Vector3 directions[4] = { Vector3(1, 0, 0), Vector3(-1, 0, 0), Vector3(0, 0, 1), Vector3(0, 0, -1) };
	for (const Vector3 &direction : directions) {
		const Vector3 normal = direction * side_cos + up * side_sin;
		r_lines.push_back(top_center + normal * p_top_radius);
		r_lines.push_back(bottom_center + normal * p_bottom_radius);
	}
}

static void add_plane(PackedVector3Array &r_lines) {
	static constexpr float HALF_PI = (float)Math::PI * 0.5f;
	static constexpr float ARROW_LENGTH = 0.3f;
	static constexpr float ARROW_HALF_WIDTH = 0.05f;
	static constexpr float ARROW_TOP_HALF_WIDTH = 0.1f;
	static constexpr float ARROW_TOP = 0.5f;
	static constexpr float RECT_SIZE = 1.0f;
	static constexpr int RECT_STEP_COUNT = 9;
	static constexpr float RECT_HALF_SIZE = RECT_SIZE * 0.5f;
	static constexpr float RECT_STEP = RECT_SIZE / RECT_STEP_COUNT;

	const Vector3 arrow[7] = {
		Vector3(0, ARROW_TOP, 0),
		Vector3(-ARROW_TOP_HALF_WIDTH, ARROW_LENGTH, 0),
		Vector3(-ARROW_HALF_WIDTH, ARROW_LENGTH, 0),
		Vector3(-ARROW_HALF_WIDTH, 0, 0),
		Vector3(ARROW_HALF_WIDTH, 0, 0),
		Vector3(ARROW_HALF_WIDTH, ARROW_LENGTH, 0),
		Vector3(ARROW_TOP_HALF_WIDTH, ARROW_LENGTH, 0),
	};
	for (int i = 0; i < 2; i++) {
		const Basis turn(Vector3(0, 1, 0), HALF_PI * i);
		for (int j = 0; j < 7; j++) {
			r_lines.push_back(turn.xform(arrow[j]));
			r_lines.push_back(turn.xform(arrow[(j + 1) % 7]));
		}
	}

	for (int i = 0; i < 4; i++) {
		const Basis turn(Vector3(0, 1, 0), HALF_PI * i);
		for (int j = 0; j < RECT_STEP_COUNT; j += 2) {
			r_lines.push_back(turn.xform(Vector3(RECT_HALF_SIZE, 0, RECT_HALF_SIZE - RECT_STEP * j)));
			r_lines.push_back(turn.xform(Vector3(RECT_HALF_SIZE, 0, RECT_HALF_SIZE - RECT_STEP * (j + 1))));
		}
	}
}

void BoneClothCollision3DGizmoPlugin::_bind_methods() {
}

BoneClothCollision3DGizmoPlugin::BoneClothCollision3DGizmoPlugin() {
	Ref<EditorSettings> settings = EditorInterface::get_singleton()->get_editor_settings();
	create_material("collision", settings->get_setting("editors/3d_gizmos/gizmo_colors/spring_bone_collision"), false, true);
	create_material("inside_collision", settings->get_setting("editors/3d_gizmos/gizmo_colors/spring_bone_inside_collision"), false, true);
	create_material("mirror_collision", Color(0.5, 1.0, 0.5), false, true);
	create_handle_material("handles");
}

bool BoneClothCollision3DGizmoPlugin::_has_gizmo(Node3D *p_for_node_3d) const {
	return Object::cast_to<BoneClothCollision3D>(p_for_node_3d) != nullptr;
}

String BoneClothCollision3DGizmoPlugin::_get_gizmo_name() const {
	return "BoneClothCollision3D";
}

int32_t BoneClothCollision3DGizmoPlugin::_get_priority() const {
	return -1;
}

String BoneClothCollision3DGizmoPlugin::_get_handle_name(const Ref<EditorNode3DGizmo> &p_gizmo, int32_t p_handle_id, bool p_secondary) const {
	Node3D *node = p_gizmo->get_node_3d();
	if (Object::cast_to<BoneClothCollisionSphere3D>(node)) {
		return "Radius";
	}
	if (Object::cast_to<BoneClothCollisionCapsule3D>(node)) {
		return p_handle_id < 2 ? "Height" : "Radius";
	}
	if (Object::cast_to<BoneClothCollisionTaperedCapsule3D>(node)) {
		static const char *names[4] = { "Height", "Height", "Top Radius", "Bottom Radius" };
		return names[p_handle_id];
	}
	if (Object::cast_to<BoneClothCollisionBox3D>(node)) {
		static const char *names[3] = { "Size X", "Size Y", "Size Z" };
		return names[p_handle_id / 2];
	}
	return "";
}

Variant BoneClothCollision3DGizmoPlugin::_get_handle_value(const Ref<EditorNode3DGizmo> &p_gizmo, int32_t p_handle_id, bool p_secondary) const {
	Node3D *node = p_gizmo->get_node_3d();
	BoneClothCollisionSphere3D *sphere = Object::cast_to<BoneClothCollisionSphere3D>(node);
	if (sphere) {
		return sphere->get_radius();
	}
	BoneClothCollisionCapsule3D *capsule = Object::cast_to<BoneClothCollisionCapsule3D>(node);
	if (capsule) {
		return Vector3(capsule->get_radius(), capsule->get_radius(), capsule->get_height());
	}
	BoneClothCollisionTaperedCapsule3D *tapered_capsule = Object::cast_to<BoneClothCollisionTaperedCapsule3D>(node);
	if (tapered_capsule) {
		return Vector3(tapered_capsule->get_top_radius(), tapered_capsule->get_bottom_radius(), tapered_capsule->get_height());
	}
	BoneClothCollisionBox3D *box = Object::cast_to<BoneClothCollisionBox3D>(node);
	if (box) {
		return box->get_size();
	}
	return Variant();
}

void BoneClothCollision3DGizmoPlugin::_begin_handle_action(const Ref<EditorNode3DGizmo> &p_gizmo, int32_t p_handle_id, bool p_secondary) {
	initial_value = _get_handle_value(p_gizmo, p_handle_id, p_secondary);
	initial_transform = p_gizmo->get_node_3d()->get_global_transform();
	const BoneClothCollision3D *collision = Object::cast_to<BoneClothCollision3D>(p_gizmo->get_node_3d());
	initial_position_offset = collision->get_position_offset();
	initial_rotation_offset = collision->get_rotation_offset();
}

float BoneClothCollision3DGizmoPlugin::_get_distance_along(const Vector3 &p_from, const Vector3 &p_direction, Camera3D *p_camera, const Vector2 &p_screen_pos) const {
	const Transform3D to_node = initial_transform.affine_inverse();
	const Vector3 ray_from = to_node.xform(p_camera->project_ray_origin(p_screen_pos));
	const Vector3 ray_to = to_node.xform(p_camera->project_ray_origin(p_screen_pos) + p_camera->project_ray_normal(p_screen_pos) * 4096.0f);
	const PackedVector3Array closest = Geometry3D::get_singleton()->get_closest_points_between_segments(p_from - p_direction * 4096.0f, p_from + p_direction * 4096.0f, ray_from, ray_to);
	return p_direction.dot(closest[0] - p_from);
}

float BoneClothCollision3DGizmoPlugin::_drag_face(Node3D *p_node, const Vector3 &p_direction, float p_initial_size, Camera3D *p_camera, const Vector2 &p_screen_pos) const {
	const float distance = _get_distance_along(Vector3(), p_direction, p_camera, p_screen_pos);
	const bool keep_center = Input::get_singleton()->is_key_pressed(KEY_ALT);
	const float size = MAX(keep_center ? distance * 2.0f : p_initial_size * 0.5f + distance, MIN_SIZE);
	p_node->set_global_position(keep_center ? initial_transform.origin : initial_transform.xform(p_direction * ((size - p_initial_size) * 0.5f)));
	return size;
}

void BoneClothCollision3DGizmoPlugin::_set_handle(const Ref<EditorNode3DGizmo> &p_gizmo, int32_t p_handle_id, bool p_secondary, Camera3D *p_camera, const Vector2 &p_screen_pos) {
	Node3D *node = p_gizmo->get_node_3d();
	const Vector3 up(0, 1, 0);
	const Vector3 side(1, 0, 0);

	BoneClothCollisionSphere3D *sphere = Object::cast_to<BoneClothCollisionSphere3D>(node);
	if (sphere) {
		sphere->set_radius(MAX(_get_distance_along(Vector3(), side, p_camera, p_screen_pos), MIN_SIZE));
		return;
	}

	BoneClothCollisionBox3D *box = Object::cast_to<BoneClothCollisionBox3D>(node);
	if (box) {
		const int axis = p_handle_id / 2;
		Vector3 direction;
		direction[axis] = p_handle_id % 2 == 0 ? 1.0f : -1.0f;
		Vector3 size = initial_value;
		size[axis] = _drag_face(node, direction, size[axis], p_camera, p_screen_pos);
		box->set_size(size);
		return;
	}

	BoneClothCollisionCapsule3D *capsule = Object::cast_to<BoneClothCollisionCapsule3D>(node);
	BoneClothCollisionTaperedCapsule3D *tapered_capsule = Object::cast_to<BoneClothCollisionTaperedCapsule3D>(node);
	if (!capsule && !tapered_capsule) {
		return;
	}

	const Vector3 initial = initial_value;
	float top_radius = initial.x;
	float bottom_radius = initial.y;
	float height = initial.z;
	if (p_handle_id < 2) {
		height = _drag_face(node, up * (p_handle_id == 0 ? 1.0f : -1.0f), height, p_camera, p_screen_pos);
		top_radius = MIN(top_radius, height * 0.5f);
		bottom_radius = MIN(bottom_radius, height * 0.5f);
	} else if (capsule) {
		top_radius = MAX(_get_distance_along(Vector3(), side, p_camera, p_screen_pos), MIN_SIZE);
		height = MAX(height, top_radius * 2.0f);
	} else if (p_handle_id == 2) {
		const float distance = _get_distance_along(up * (height * 0.5f - top_radius), side, p_camera, p_screen_pos);
		top_radius = MAX(distance, MIN_SIZE);
		height = MAX(height, top_radius * 2.0f);
	} else {
		const float distance = _get_distance_along(up * (bottom_radius - height * 0.5f), side, p_camera, p_screen_pos);
		bottom_radius = MAX(distance, MIN_SIZE);
		height = MAX(height, bottom_radius * 2.0f);
	}

	if (capsule) {
		capsule->set_height(height);
		capsule->set_radius(top_radius);
	} else {
		tapered_capsule->set_height(height);
		tapered_capsule->set_top_radius(top_radius);
		tapered_capsule->set_bottom_radius(bottom_radius);
	}
}

void BoneClothCollision3DGizmoPlugin::_commit_handle(const Ref<EditorNode3DGizmo> &p_gizmo, int32_t p_handle_id, bool p_secondary, const Variant &p_restore, bool p_cancel) {
	Node3D *node = p_gizmo->get_node_3d();

	PackedStringArray properties;
	Array initial_values;
	if (Object::cast_to<BoneClothCollisionSphere3D>(node)) {
		properties = { "radius" };
		initial_values = { initial_value };
	} else if (Object::cast_to<BoneClothCollisionCapsule3D>(node)) {
		const Vector3 initial = initial_value;
		properties = { "radius", "height" };
		initial_values = { initial.x, initial.z };
	} else if (Object::cast_to<BoneClothCollisionTaperedCapsule3D>(node)) {
		const Vector3 initial = initial_value;
		properties = { "top_radius", "bottom_radius", "height" };
		initial_values = { initial.x, initial.y, initial.z };
	} else if (Object::cast_to<BoneClothCollisionBox3D>(node)) {
		properties = { "size" };
		initial_values = { initial_value };
	} else {
		return;
	}

	// 본에 붙은 콜라이더는 global_position을 되돌리면 그때의 본 포즈로 offset을 다시 계산한다.
	if (Object::cast_to<BoneClothCollision3D>(node)->get_bone() >= 0) {
		properties.append_array({ "position_offset", "rotation_offset" });
		initial_values.append_array({ initial_position_offset, initial_rotation_offset });
	} else {
		properties.push_back("global_position");
		initial_values.push_back(initial_transform.origin);
	}

	if (p_cancel) {
		for (int64_t i = 0; i < properties.size(); i++) {
			node->set(properties[i], initial_values[i]);
		}

		return;
	}

	EditorUndoRedoManager *undo_redo = EditorInterface::get_singleton()->get_editor_undo_redo();
	undo_redo->create_action("Change Collision " + _get_handle_name(p_gizmo, p_handle_id, p_secondary));
	for (int64_t i = 0; i < properties.size(); i++) {
		undo_redo->add_do_property(node, properties[i], node->get(properties[i]));
		undo_redo->add_undo_property(node, properties[i], initial_values[i]);
	}

	undo_redo->commit_action();
}

void BoneClothCollision3DGizmoPlugin::_redraw(const Ref<EditorNode3DGizmo> &p_gizmo) {
	p_gizmo->clear();
	Node3D *node = p_gizmo->get_node_3d();

	PackedVector3Array lines;
	PackedVector3Array handles;
	bool inside = false;

	BoneClothCollisionSphere3D *sphere = Object::cast_to<BoneClothCollisionSphere3D>(node);
	if (sphere) {
		add_sphere(lines, Vector3(), sphere->get_radius());
		handles.push_back(Vector3(sphere->get_radius(), 0, 0));
		inside = sphere->is_inside();
	}

	BoneClothCollisionCapsule3D *capsule = Object::cast_to<BoneClothCollisionCapsule3D>(node);
	if (capsule) {
		add_tapered_capsule(lines, capsule->get_radius(), capsule->get_radius(), capsule->get_height());
		handles.push_back(Vector3(0, capsule->get_height() * 0.5f, 0));
		handles.push_back(Vector3(0, capsule->get_height() * -0.5f, 0));
		handles.push_back(Vector3(capsule->get_radius(), 0, 0));
		inside = capsule->is_inside();
	}

	BoneClothCollisionTaperedCapsule3D *tapered_capsule = Object::cast_to<BoneClothCollisionTaperedCapsule3D>(node);
	if (tapered_capsule) {
		const float top_radius = tapered_capsule->get_top_radius();
		const float bottom_radius = tapered_capsule->get_bottom_radius();
		const float half_height = tapered_capsule->get_height() * 0.5f;
		add_tapered_capsule(lines, top_radius, bottom_radius, tapered_capsule->get_height());
		handles.push_back(Vector3(0, half_height, 0));
		handles.push_back(Vector3(0, -half_height, 0));
		handles.push_back(Vector3(top_radius, half_height - top_radius, 0));
		handles.push_back(Vector3(bottom_radius, bottom_radius - half_height, 0));
		inside = tapered_capsule->is_inside();
	}

	BoneClothCollisionPlane3D *plane = Object::cast_to<BoneClothCollisionPlane3D>(node);
	if (plane) {
		add_plane(lines);
	}

	BoneClothCollisionBox3D *box = Object::cast_to<BoneClothCollisionBox3D>(node);
	if (box) {
		const Vector3 size = box->get_size();
		add_box(lines, size);
		for (int i = 0; i < 3; i++) {
			Vector3 half;
			half[i] = size[i] * 0.5f;
			handles.push_back(half);
			handles.push_back(-half);
		}
	}

	if (!handles.is_empty()) {
		p_gizmo->add_handles(handles, get_material("handles"), PackedInt32Array());
	}
	if (lines.is_empty()) {
		return;
	}

	p_gizmo->add_lines(lines, get_material(inside ? "inside_collision" : "collision", p_gizmo));
	p_gizmo->add_collision_segments(lines);

	BoneClothCollision3D *collision = Object::cast_to<BoneClothCollision3D>(node);
	Skeleton3D *skeleton = collision->get_skeleton();
	if (skeleton && collision->has_mirror()) {
		const Transform3D to_mirror = node->get_global_transform().affine_inverse() * skeleton->get_global_transform() * collision->mirror_pose;
		PackedVector3Array mirror_lines;
		mirror_lines.resize(lines.size());
		for (int64_t i = 0; i < lines.size(); i++) {
			mirror_lines[i] = to_mirror.xform(lines[i]);
		}

		p_gizmo->add_lines(mirror_lines, get_material("mirror_collision", p_gizmo));
		p_gizmo->add_collision_segments(mirror_lines);
	}
}

void BoneClothSimulator3DGizmoPlugin::_bind_methods() {
}

BoneClothSimulator3DGizmoPlugin::BoneClothSimulator3DGizmoPlugin() {
	Ref<EditorSettings> settings = EditorInterface::get_singleton()->get_editor_settings();
	create_material("joint", settings->get_setting("editors/3d_gizmos/gizmo_colors/spring_bone_joint"), false, true);
	create_material("max_distance", settings->get_setting("editors/3d_gizmos/gizmo_colors/joint"), false, true);
	create_material("backstop", settings->get_setting("editors/3d_gizmos/gizmo_colors/occluder"), false, true);
	create_material("brush", BoneClothMeshPainter::BRUSH_COLOR, false, true);

	static constexpr const char *POINT_SHADER = R"(
uniform sampler2D texture_albedo : source_color;
uniform float point_size : hint_range(0, 128) = 32;
uniform float opacity = 1.0;

void vertex() {
	if (!OUTPUT_IS_SRGB) {
		COLOR.rgb = mix(pow((COLOR.rgb + vec3(0.055)) * (1.0 / (1.0 + 0.055)), vec3(2.4)), COLOR.rgb * (1.0 / 12.92), lessThan(COLOR.rgb, vec3(0.04045)));
	}
	POINT_SIZE = point_size;
}

void fragment() {
	vec4 albedo_tex = texture(texture_albedo, POINT_COORD);
	ALBEDO = min(albedo_tex.rgb + COLOR.rgb, vec3(1.0));
	if (albedo_tex.a < 0.5) {
		discard;
	}
	ALPHA = albedo_tex.a * opacity;
}
)";
	const Ref<Texture2D> icon = EditorInterface::get_singleton()->get_editor_theme()->get_icon("EditorBoneHandle", "EditorIcons");
	for (const bool through : { false, true }) {
		Ref<Shader> shader;
		shader.instantiate();
		// 뚫고 그리는 점이 깊이를 쓰면 메시의 깊이를 덮어써서, 메시 뒤의 점이 진하게 보인다.
		const String depth = through ?"depth_draw_never, depth_test_disabled" : "depth_draw_always";
		shader->set_code("shader_type spatial;\nrender_mode unshaded, shadows_disabled, fog_disabled, " + depth + ";\n" + String(POINT_SHADER));
		Ref<ShaderMaterial> &material = through ? paint_points_through : paint_points;
		material.instantiate();
		material->set_shader(shader);
		material->set_shader_parameter("point_size", icon->get_width());
		material->set_shader_parameter("texture_albedo", icon);
	}
	paint_points_through->set_shader_parameter("opacity", HIDDEN_POINT_OPACITY);
	paint_points_through->set_render_priority(paint_points->get_render_priority() - 1);
}

bool BoneClothSimulator3DGizmoPlugin::_has_gizmo(Node3D *p_for_node_3d) const {
	return Object::cast_to<BoneClothSimulator3D>(p_for_node_3d) != nullptr;
}

String BoneClothSimulator3DGizmoPlugin::_get_gizmo_name() const {
	return "BoneClothSimulator3D";
}

int32_t BoneClothSimulator3DGizmoPlugin::_get_priority() const {
	return -1;
}

static bool is_simulator_selected(BoneClothSimulator3D *p_simulator) {
	const TypedArray<Node> nodes = EditorInterface::get_singleton()->get_selection()->get_selected_nodes();
	for (int64_t i = 0; i < nodes.size(); i++) {
		Node *node = Object::cast_to<Node>(nodes[i]);
		if (node == p_simulator || (Object::cast_to<BoneClothCollision3D>(node) && node->get_parent() == p_simulator)) {
			return true;
		}
	}
	return false;
}

static void add_skeleton_lines(const Ref<EditorNode3DGizmo> &p_gizmo, PackedVector3Array &r_lines, const Transform3D &p_to_node, const Ref<Material> &p_material) {
	if (r_lines.is_empty()) {
		return;
	}

	Vector3 *points = r_lines.ptrw();
	for (int64_t i = 0; i < r_lines.size(); i++) {
		points[i] = p_to_node.xform(points[i]);
	}

	p_gizmo->add_lines(r_lines, p_material);
	p_gizmo->add_collision_segments(r_lines);
}

void BoneClothSimulator3DGizmoPlugin::_redraw(const Ref<EditorNode3DGizmo> &p_gizmo) {
	static constexpr float CONE_SCALE = 0.5f;
	static constexpr int CONE_LINE_COUNT = 4;
	static constexpr int LIMIT_BOUNDARY_STEPS = 32;
	static constexpr float BACKSTOP_MARK = 0.02f;

	p_gizmo->clear();
	BoneClothSimulator3D *simulator = Object::cast_to<BoneClothSimulator3D>(p_gizmo->get_node_3d());
	Skeleton3D *skeleton = simulator->get_skeleton();

	if (skeleton && painter && painter->is_painting(simulator)) {
		PackedVector3Array points;
		PackedColorArray colors;
		PackedVector3Array brush_lines;
		painter->get_drawing(points, colors, brush_lines);
		if (points.is_empty()) {
			return;
		}

		const Transform3D to_node = simulator->get_global_transform().affine_inverse() * skeleton->get_global_transform();
		Vector3 *positions = points.ptrw();
		for (int64_t i = 0; i < points.size(); i++) {
			positions[i] = to_node.xform(positions[i]);
		}
		Array arrays;
		arrays.resize(Mesh::ARRAY_MAX);
		arrays[Mesh::ARRAY_VERTEX] = points;
		arrays[Mesh::ARRAY_COLOR] = colors;
		Ref<ArrayMesh> mesh;
		mesh.instantiate();
		mesh->add_surface_from_arrays(Mesh::PRIMITIVE_POINTS, arrays);
		if (painter->is_through()) {
			p_gizmo->add_mesh(mesh, paint_points_through);
		}
		p_gizmo->add_mesh(mesh, paint_points);
		add_skeleton_lines(p_gizmo, brush_lines, to_node, get_material("brush", p_gizmo));
		return;
	}

	if (!skeleton || simulator->joints_dirty || !is_simulator_selected(simulator)) {
		return;
	}

	const bool show_radius = is_bone_cloth_shown(SHOW_RADIUS);
	const bool show_limit_angle = is_bone_cloth_shown(SHOW_LIMIT_ANGLE);
	const bool show_max_distance = is_bone_cloth_shown(SHOW_MAX_DISTANCE);
	const bool show_backstop = is_bone_cloth_shown(SHOW_BACKSTOP) && simulator->backstop_bone >= 0;
	const float mark = BACKSTOP_MARK * simulator->units_per_meter;

	PackedVector3Array lines;
	PackedVector3Array max_distance_lines;
	PackedVector3Array backstop_lines;

	for (const BoneClothSimulator3D::Chain &chain : simulator->_get_chains()) {
		for (uint32_t i = 1; i < chain.joints.size(); i++) {
			const BoneClothSimulator3D::Joint &joint = chain.joints[i];
			const BoneClothSimulator3D::Joint &parent = chain.joints[i - 1];
			lines.push_back(parent.display_location);
			lines.push_back(joint.display_location);
			if (show_radius) {
				add_sphere(lines, joint.display_location, joint.radius);
			}

			if (show_max_distance && simulator->max_distance > 0.0f) {
				add_sphere(max_distance_lines, joint.current_pose_location, joint.max_distance);
			}

			const Vector3 outward = joint.current_pose_location - simulator->backstop_center;
			if (show_backstop && !outward.is_zero_approx()) {
				const Vector3 normal = outward.normalized();
				const Vector3 wall = joint.current_pose_location - normal * joint.backstop_distance;
				const Vector3 axis_x = normal.get_any_perpendicular();
				add_arc(backstop_lines, wall, axis_x, normal.cross(axis_x), mark, 0.0f, Math::TAU);
				backstop_lines.push_back(wall);
				backstop_lines.push_back(wall + normal * mark);
			}

			const Vector3 pose_vector = joint.current_pose_location - parent.current_pose_location;
			const float length = pose_vector.length();
			const bool per_axis = simulator->limit_angle_mode == BoneClothSimulator3D::LIMIT_ANGLE_MODE_PER_AXIS;
			if (!show_limit_angle || (!per_axis && simulator->limit_angle <= 0.0f) || length < CMP_EPSILON) {
				continue;
			}

			const Vector3 apex = parent.display_location;
			const Vector3 direction = pose_vector / length;
			const float cone_length = length * CONE_SCALE;
			lines.push_back(apex);
			lines.push_back(apex + direction * cone_length);

			if (per_axis) {
				const SwingFrame frame = make_swing_frame(parent.pose_basis, joint.twist_axis, direction);
				Vector3 previous = apex + compose_swing(frame, direction, get_limit_boundary(joint.swing_limit, 0.0f)) * cone_length;
				for (int k = 1; k <= LIMIT_BOUNDARY_STEPS; k++) {
					const Vector3 point = apex + compose_swing(frame, direction, get_limit_boundary(joint.swing_limit, float(k) / LIMIT_BOUNDARY_STEPS)) * cone_length;
					lines.push_back(previous);
					lines.push_back(point);
					if (k % (LIMIT_BOUNDARY_STEPS / CONE_LINE_COUNT) == 0) {
						lines.push_back(apex);
						lines.push_back(point);
					}
					previous = point;
				}
				continue;
			}

			const float circle_radius = cone_length * Math::sin(joint.limit_angle);
			if (circle_radius < CMP_EPSILON) {
				continue;
			}

			const Vector3 circle_center = apex + direction * (cone_length * Math::cos(joint.limit_angle));
			const Vector3 axis_x = direction.get_any_perpendicular();
			const Vector3 axis_y = direction.cross(axis_x);
			add_arc(lines, circle_center, axis_x, axis_y, circle_radius, 0.0f, Math::TAU);
			for (int k = 0; k < CONE_LINE_COUNT; k++) {
				const float angle = (float)Math::TAU * k / CONE_LINE_COUNT;
				lines.push_back(apex);
				lines.push_back(circle_center + (axis_x * Math::cos(angle) + axis_y * Math::sin(angle)) * circle_radius);
			}
		}
	}

	for (const BoneClothSimulator3D::Link &link : simulator->links) {
		lines.push_back(simulator->_get_joint(link.a).display_location);
		lines.push_back(simulator->_get_joint(link.b).display_location);
	}

	if (show_backstop) {
		const Vector3 axes[3] = { Vector3(mark, 0, 0), Vector3(0, mark, 0), Vector3(0, 0, mark) };
		for (const Vector3 &axis : axes) {
			backstop_lines.push_back(simulator->backstop_center - axis);
			backstop_lines.push_back(simulator->backstop_center + axis);
		}
	}

	const Transform3D to_node = simulator->get_global_transform().affine_inverse() * skeleton->get_global_transform();
	add_skeleton_lines(p_gizmo, lines, to_node, get_material("joint", p_gizmo));
	add_skeleton_lines(p_gizmo, max_distance_lines, to_node, get_material("max_distance", p_gizmo));
	add_skeleton_lines(p_gizmo, backstop_lines, to_node, get_material("backstop", p_gizmo));
}
