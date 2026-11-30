#include "editor/bone_cloth_mesh_painter.h"

#include <godot_cpp/classes/editor_interface.hpp>
#include <godot_cpp/classes/editor_plugin.hpp>
#include <godot_cpp/classes/editor_settings.hpp>
#include <godot_cpp/classes/editor_undo_redo_manager.hpp>
#include <godot_cpp/classes/input_event_mouse_button.hpp>
#include <godot_cpp/classes/input_event_mouse_motion.hpp>
#include <godot_cpp/classes/label.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/core/class_db.hpp>

using namespace godot;

static constexpr const char *TOOL_NAMES[] = { "Move", "Fixed", "Erase" };
static constexpr const char *TOOL_TIPS[] = {
	"Paint the cloth that sways.",
	"Paint the part the cloth hangs from, such as the waistband.",
	"Erase the paint. The mesh there follows its bones.",
};
static constexpr int TOOL_PAINTS[] = {
	BoneClothSimulator3D::MESH_PAINT_MOVE,
	BoneClothSimulator3D::MESH_PAINT_FIXED,
	BoneClothSimulator3D::MESH_PAINT_NONE,
};
static constexpr float DEFAULT_BRUSH_SIZE = 0.05f;
static constexpr float POINT_LIFT = 0.1f;
static constexpr int BRUSH_STEPS = 32;

static const Color MOVE_COLOR(0.2f, 0.9f, 0.2f);
static const Color FIXED_COLOR(0.9f, 0.2f, 0.2f);
static const Color NONE_COLOR(0.5f, 0.5f, 0.5f);
static const Color BRUSH_COLOR(1.0f, 0.9f, 0.2f);

void BoneClothMeshPainter::_bind_methods() {
}

BoneClothMeshPainter::BoneClothMeshPainter() {

	tool_group.instantiate();
	tool_group->set_allow_unpress(true);
	for (int i = 0; i < TOOL_COUNT; i++) {
		Button *button = memnew(Button);
		button->set_text(TOOL_NAMES[i]);
		button->set_tooltip_text(TOOL_TIPS[i]);
		button->set_theme_type_variation("FlatButton");
		button->set_toggle_mode(true);
		button->set_button_group(tool_group);
		button->connect("toggled", callable_mp(this, &BoneClothMeshPainter::_on_tool_toggled));
		add_child(button);
		tool_buttons[i] = button;
	}

	Label *radius_label = memnew(Label);
	radius_label->set_text("Radius:");
	add_child(radius_label);
	brush_size = memnew(SpinBox);
	brush_size->set_min(0.01);
	brush_size->set_max(0.5);
	brush_size->set_step(0.01);
	brush_size->set_suffix("m");
	brush_size->set_custom_minimum_size(Vector2(90.0f * EditorInterface::get_singleton()->get_editor_scale(), 0.0f));
	brush_size->set_tooltip_text("The brush radius.");
	brush_size->set_value(EditorInterface::get_singleton()->get_editor_settings()->get_project_metadata("bone_cloth", "brush_size", DEFAULT_BRUSH_SIZE));
	brush_size->connect("value_changed", callable_mp(this, &BoneClothMeshPainter::_on_brush_size_changed));
	add_child(brush_size);

	through_button = memnew(Button);
	through_button->set_text("Through");
	through_button->set_tooltip_text("Paint every point under the brush, on the back and behind other parts too.");
	through_button->set_theme_type_variation("FlatButton");
	through_button->set_toggle_mode(true);
	through_button->set_pressed(EditorInterface::get_singleton()->get_editor_settings()->get_project_metadata("bone_cloth", "brush_through", false));
	through_button->connect("toggled", callable_mp(this, &BoneClothMeshPainter::_on_through_toggled));
	add_child(through_button);

	fill_button = memnew(Button);
	fill_button->set_text("Fill");
	fill_button->set_tooltip_text("Paint the whole mesh with the chosen tool.");
	fill_button->set_theme_type_variation("FlatButton");
	fill_button->set_disabled(true);
	fill_button->connect("pressed", callable_mp(this, &BoneClothMeshPainter::_on_fill_pressed));
	add_child(fill_button);
}

BoneClothSimulator3D *BoneClothMeshPainter::_get_simulator() const {
	return Object::cast_to<BoneClothSimulator3D>(ObjectDB::get_instance(simulator_id));
}

int BoneClothMeshPainter::_get_tool() const {
	for (int i = 0; i < TOOL_COUNT; i++) {
		if (tool_buttons[i]->is_pressed()) {
			return i;
		}
	}
	return -1;
}

void BoneClothMeshPainter::set_simulator(BoneClothSimulator3D *p_simulator) {
	BoneClothSimulator3D *old = _get_simulator();
	if (old == p_simulator) {
		_on_simulator_changed();
		return;
	}
	if (old) {
		old->disconnect("property_list_changed", callable_mp(this, &BoneClothMeshPainter::_on_simulator_changed));
	}
	if (p_simulator) {
		p_simulator->connect("property_list_changed", callable_mp(this, &BoneClothMeshPainter::_on_simulator_changed));
	}
	for (Button *button : tool_buttons) {
		button->set_pressed(false);
	}
	stroking = false;
	points_mesh = ObjectID();
	simulator_id = p_simulator ? ObjectID(p_simulator->get_instance_id()) : ObjectID();
	_on_simulator_changed();
}

void BoneClothMeshPainter::_on_simulator_changed() {
	const BoneClothSimulator3D *simulator = _get_simulator();
	const bool shown = simulator && !simulator->get_mesh_instance().is_empty();
	if (!shown) {
		for (Button *button : tool_buttons) {
			button->set_pressed(false);
		}
	}
	set_visible(shown);
}

void BoneClothMeshPainter::_on_tool_toggled(bool p_pressed) {
	fill_button->set_disabled(_get_tool() < 0);
	hit = false;
	BoneClothSimulator3D *simulator = _get_simulator();
	if (simulator) {
		simulator->update_gizmos();
	}
}

void BoneClothMeshPainter::_on_brush_size_changed(double p_value) {
	EditorInterface::get_singleton()->get_editor_settings()->set_project_metadata("bone_cloth", "brush_size", p_value);
	BoneClothSimulator3D *simulator = _get_simulator();
	if (simulator) {
		simulator->update_gizmos();
	}
}

void BoneClothMeshPainter::_on_through_toggled(bool p_pressed) {
	EditorInterface::get_singleton()->get_editor_settings()->set_project_metadata("bone_cloth", "brush_through", p_pressed);
	hit = false;
	BoneClothSimulator3D *simulator = _get_simulator();
	if (simulator) {
		simulator->update_gizmos();
	}
}

bool BoneClothMeshPainter::is_painting(const BoneClothSimulator3D *p_simulator) const {
	return p_simulator && p_simulator->get_instance_id() == uint64_t(simulator_id) && _get_tool() >= 0;
}

bool BoneClothMeshPainter::is_through() const {
	return through_button->is_pressed();
}

bool BoneClothMeshPainter::_update_points(BoneClothSimulator3D *p_simulator) {
	Skeleton3D *skeleton = p_simulator->get_skeleton();
	const MeshInstance3D *mesh_node = Object::cast_to<MeshInstance3D>(p_simulator->get_node_or_null(p_simulator->mesh_instance));
	if (!skeleton || !mesh_node || mesh_node->get_mesh().is_null()) {
		points_mesh = ObjectID();
		return false;
	}

	const ObjectID mesh_id = ObjectID(mesh_node->get_mesh()->get_instance_id());
	const ObjectID skeleton_id = ObjectID(skeleton->get_instance_id());
	if (mesh_id != points_mesh || skeleton_id != points_skeleton || p_simulator->mesh_point_spacing != points_spacing || p_simulator->units_per_meter != points_units) {
		points = BoneClothSimulator3D::MeshPoints();
		LocalVector<LocalVector<uint32_t>> to_points;
		if (!p_simulator->_weld_mesh(skeleton, points, to_points)) {
			points_mesh = ObjectID();
			return false;
		}
		p_simulator->_reduce_mesh(points);

		normals.resize(points.positions.size());
		for (Vector3 &normal : normals) {
			normal = Vector3();
		}
		for (uint32_t i = 0; i < points.indices.size(); i += 3) {
			const Vector3 &a = points.positions[points.indices[i]];
			// Godot은 앞면을 시계 방향으로 감기 때문에 이 순서여야 법선이 바깥을 향한다.
			const Vector3 normal = (points.positions[points.indices[i + 2]] - a).cross(points.positions[points.indices[i + 1]] - a);
			for (int e = 0; e < 3; e++) {
				normals[points.indices[i + e]] += normal;
			}
		}
		for (Vector3 &normal : normals) {
			normal = normal.normalized();
		}

		points_mesh = mesh_id;
		points_skeleton = skeleton_id;
		points_spacing = p_simulator->mesh_point_spacing;
		points_units = p_simulator->units_per_meter;
		paints.clear();
	}

	if (!stroking && (paints.size() != points.positions.size() || p_simulator->mesh_paint != points_paint)) {
		p_simulator->_read_paint(points.positions, points_units, paints);
		points_paint = p_simulator->mesh_paint;
	}
	return !points.positions.is_empty();
}

void BoneClothMeshPainter::_pose_points(Skeleton3D *p_skeleton) {
	LocalVector<Transform3D> skins;
	skins.resize(p_skeleton->get_bone_count());
	for (uint32_t b = 0; b < skins.size(); b++) {
		skins[b] = p_skeleton->get_bone_global_pose(b) * p_skeleton->get_bone_global_rest(b).affine_inverse();
	}

	posed_positions.resize(points.positions.size());
	posed_normals.resize(points.positions.size());
	for (uint32_t p = 0; p < points.positions.size(); p++) {
		const BoneClothSimulator3D::MeshWeights &weights = points.weights[p];
		Vector3 position;
		Vector3 normal;
		float total = 0.0f;
		for (int k = 0; k < 4; k++) {
			const int bone = weights.bones[k];
			if (bone < 0 || bone >= int(skins.size()) || weights.weights[k] <= 0.0f) {
				continue;
			}
			position += skins[bone].xform(points.positions[p]) * weights.weights[k];
			normal += skins[bone].basis.xform(normals[p]) * weights.weights[k];
			total += weights.weights[k];
		}
		posed_positions[p] = total > 0.0f ? position : points.positions[p];
		posed_normals[p] = total > 0.0f ? normal.normalized() : normals[p];
	}
}

void BoneClothMeshPainter::_find_hit(BoneClothSimulator3D *p_simulator, Camera3D *p_camera, const Vector2 &p_position) {
	const Transform3D to_skeleton = p_simulator->get_skeleton()->get_global_transform().affine_inverse();
	const Vector3 from = to_skeleton.xform(p_camera->project_ray_origin(p_position));
	const Vector3 direction = to_skeleton.basis.xform(p_camera->project_ray_normal(p_position)).normalized();
	view_direction = to_skeleton.basis.xform(-p_camera->get_global_transform().basis.get_column(2)).normalized();
	ray_origin = from;
	ray_direction = direction;

	hit = false;
	float nearest = FLT_MAX;
	if (is_through()) {
		const float radius = float(brush_size->get_value()) * points_units;
		hit_normal = -direction;
		for (uint32_t p = 0; p < posed_positions.size(); p++) {
			const float t = (posed_positions[p] - from).dot(direction);
			if (t < nearest && _in_brush(p, radius, true)) {
				nearest = t;
				hit = true;
				hit_position = from + direction * t;
			}
		}
		return;
	}
	for (uint32_t i = 0; i < points.indices.size(); i += 3) {
		const Vector3 &a = posed_positions[points.indices[i]];
		const Vector3 edge_b = posed_positions[points.indices[i + 1]] - a;
		const Vector3 edge_c = posed_positions[points.indices[i + 2]] - a;
		const Vector3 normal = edge_c.cross(edge_b);
		if (normal.dot(direction) >= 0.0f) {
			continue;
		}

		const Vector3 across = direction.cross(edge_c);
		const float det = edge_b.dot(across);
		if (Math::abs(det) < 1e-12f) {
			continue;
		}
		const Vector3 offset = from - a;
		const float u = offset.dot(across) / det;
		const Vector3 up = offset.cross(edge_b);
		const float v = direction.dot(up) / det;
		const float t = edge_c.dot(up) / det;
		if (u < 0.0f || v < 0.0f || u + v > 1.0f || t <= 0.0f || t >= nearest) {
			continue;
		}
		nearest = t;
		hit = true;
		hit_position = from + direction * t;
		hit_normal = normal.normalized();
	}
}

bool BoneClothMeshPainter::_in_brush(uint32_t p_point, float p_radius, bool p_through) const {
	const Vector3 &position = posed_positions[p_point];
	if (p_through) {
		const Vector3 offset = position - ray_origin;
		const float t = offset.dot(ray_direction);
		return t > 0.0f && (offset - ray_direction * t).length_squared() <= p_radius * p_radius;
	}
	return position.distance_to(hit_position) <= p_radius && posed_normals[p_point].dot(view_direction) < 0.0f;
}

bool BoneClothMeshPainter::_paint_brush() {
	if (!hit) {
		return false;
	}
	const int paint = TOOL_PAINTS[_get_tool()];
	const float radius = float(brush_size->get_value()) * points_units;
	const bool through = is_through();
	bool changed = false;
	for (uint32_t p = 0; p < paints.size(); p++) {
		if (paints[p] != paint && _in_brush(p, radius, through)) {
			paints[p] = paint;
			changed = true;
		}
	}
	return changed;
}

void BoneClothMeshPainter::_commit(BoneClothSimulator3D *p_simulator, const PackedVector4Array &p_old_paint, float p_old_spacing) {
	PackedVector4Array paint;
	paint.resize(points.positions.size());
	for (uint32_t p = 0; p < points.positions.size(); p++) {
		const Vector3 &position = points.positions[p];
		paint.set(p, Vector4(position.x, position.y, position.z, float(paints[p])));
	}
	const float spacing = p_simulator->mesh_point_spacing;
	if (paint == p_old_paint && spacing == p_old_spacing) {
		return;
	}

	EditorUndoRedoManager *undo_redo = EditorInterface::get_singleton()->get_editor_undo_redo();
	undo_redo->create_action("Paint Bone Cloth Mesh", UndoRedo::MERGE_DISABLE, p_simulator);
	undo_redo->add_do_property(p_simulator, "mesh_paint", paint);
	undo_redo->add_do_property(p_simulator, "mesh_paint_spacing", spacing);
	undo_redo->add_do_method(p_simulator, "update_gizmos");
	undo_redo->add_undo_property(p_simulator, "mesh_paint", p_old_paint);
	undo_redo->add_undo_property(p_simulator, "mesh_paint_spacing", p_old_spacing);
	undo_redo->add_undo_method(p_simulator, "update_gizmos");
	undo_redo->commit_action();
	points_paint = paint;
}

void BoneClothMeshPainter::_on_fill_pressed() {
	BoneClothSimulator3D *simulator = _get_simulator();
	const int tool = _get_tool();
	if (!simulator || tool < 0 || !_update_points(simulator)) {
		return;
	}
	for (int &paint : paints) {
		paint = TOOL_PAINTS[tool];
	}
	_commit(simulator, simulator->mesh_paint, simulator->mesh_paint_spacing);
}

int32_t BoneClothMeshPainter::forward_3d_gui_input(Camera3D *p_camera, const Ref<InputEvent> &p_event) {
	BoneClothSimulator3D *simulator = _get_simulator();
	if (!simulator || _get_tool() < 0 || !_update_points(simulator)) {
		return EditorPlugin::AFTER_GUI_INPUT_PASS;
	}
	Skeleton3D *skeleton = simulator->get_skeleton();

	const Ref<InputEventMouseButton> button = p_event;
	if (button.is_valid() && button->get_button_index() == MOUSE_BUTTON_LEFT) {
		if (button->is_pressed() && !button->is_alt_pressed()) {
			stroking = true;
			stroke_paint = simulator->mesh_paint;
			stroke_spacing = simulator->mesh_paint_spacing;
			_pose_points(skeleton);
			_find_hit(simulator, p_camera, button->get_position());
			stroke_changed = _paint_brush();
			simulator->update_gizmos();
			return EditorPlugin::AFTER_GUI_INPUT_STOP;
		}
		if (!button->is_pressed() && stroking) {
			stroking = false;
			if (stroke_changed) {
				_commit(simulator, stroke_paint, stroke_spacing);
			}
			return EditorPlugin::AFTER_GUI_INPUT_STOP;
		}
		return EditorPlugin::AFTER_GUI_INPUT_PASS;
	}

	const Ref<InputEventMouseMotion> motion = p_event;
	if (motion.is_valid()) {
		_pose_points(skeleton);
		_find_hit(simulator, p_camera, motion->get_position());
		if (stroking) {
			stroke_changed = _paint_brush() || stroke_changed;
		}
		simulator->update_gizmos();
		return stroking ? EditorPlugin::AFTER_GUI_INPUT_STOP : EditorPlugin::AFTER_GUI_INPUT_PASS;
	}
	return EditorPlugin::AFTER_GUI_INPUT_PASS;
}

void BoneClothMeshPainter::get_drawing(PackedVector3Array &r_points, PackedColorArray &r_colors, PackedVector3Array &r_brush_lines) {
	BoneClothSimulator3D *simulator = _get_simulator();
	if (!simulator || _get_tool() < 0 || !_update_points(simulator)) {
		return;
	}
	_pose_points(simulator->get_skeleton());

	const float lift = points_spacing * points_units * POINT_LIFT;
	const float radius = float(brush_size->get_value()) * points_units;
	const bool through = is_through();
	for (uint32_t p = 0; p < paints.size(); p++) {
		r_points.push_back(posed_positions[p] + posed_normals[p] * lift);
		Color color = paints[p] == BoneClothSimulator3D::MESH_PAINT_MOVE ? MOVE_COLOR : (paints[p] == BoneClothSimulator3D::MESH_PAINT_FIXED ? FIXED_COLOR : NONE_COLOR);
		if (hit && _in_brush(p, radius, through)) {
			color = BRUSH_COLOR;
		}
		r_colors.push_back(color);
	}

	if (!hit) {
		return;
	}
	const Vector3 axis_x = hit_normal.get_any_perpendicular();
	const Vector3 axis_y = hit_normal.cross(axis_x);
	const Vector3 center = hit_position + hit_normal * lift;
	for (int k = 0; k < BRUSH_STEPS; k++) {
		const float from = float(Math::TAU) * k / BRUSH_STEPS;
		const float to = float(Math::TAU) * (k + 1) / BRUSH_STEPS;
		r_brush_lines.push_back(center + (axis_x * Math::cos(from) + axis_y * Math::sin(from)) * radius);
		r_brush_lines.push_back(center + (axis_x * Math::cos(to) + axis_y * Math::sin(to)) * radius);
	}
}
