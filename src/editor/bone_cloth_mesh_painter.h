#pragma once

#include "bone_cloth_simulator_3d.h"

#include <godot_cpp/classes/button.hpp>
#include <godot_cpp/classes/button_group.hpp>
#include <godot_cpp/classes/camera3d.hpp>
#include <godot_cpp/classes/h_box_container.hpp>
#include <godot_cpp/classes/input_event.hpp>
#include <godot_cpp/classes/spin_box.hpp>

using namespace godot;

class BoneClothMeshPainter : public HBoxContainer {
	GDCLASS(BoneClothMeshPainter, HBoxContainer)

	static constexpr int TOOL_COUNT = 3;

	ObjectID simulator_id;
	Ref<ButtonGroup> tool_group;
	Button *tool_buttons[TOOL_COUNT] = {};
	SpinBox *brush_size = nullptr;
	Button *through_button = nullptr;
	Button *fill_button = nullptr;

	ObjectID points_mesh;
	ObjectID points_skeleton;
	float points_spacing = 0.0f;
	float points_units = 0.0f;
	PackedVector4Array points_paint;
	BoneClothSimulator3D::MeshPoints points;
	LocalVector<Vector3> normals;
	LocalVector<int> paints;
	LocalVector<Vector3> posed_positions;
	LocalVector<Vector3> posed_normals;

	bool hit = false;
	Vector3 hit_position;
	Vector3 hit_normal;
	Vector3 view_direction;
	Vector3 ray_origin;
	Vector3 ray_direction;
	bool stroking = false;
	bool stroke_changed = false;
	PackedVector4Array stroke_paint;
	float stroke_spacing = 0.0f;

	BoneClothSimulator3D *_get_simulator() const;
	int _get_tool() const;
	bool _update_points(BoneClothSimulator3D *p_simulator);
	void _pose_points(Skeleton3D *p_skeleton);
	void _find_hit(BoneClothSimulator3D *p_simulator, Camera3D *p_camera, const Vector2 &p_position);
	bool _in_brush(uint32_t p_point, float p_radius, bool p_through) const;
	bool _paint_brush();
	void _commit(BoneClothSimulator3D *p_simulator, const PackedVector4Array &p_old_paint, float p_old_spacing);
	void _on_tool_toggled(bool p_pressed);
	void _on_brush_size_changed(double p_value);
	void _on_through_toggled(bool p_pressed);
	void _on_fill_pressed();
	void _on_simulator_changed();

protected:
	static void _bind_methods();

public:
	static constexpr Color BRUSH_COLOR = Color(1.0f, 0.9f, 0.2f);

	void set_simulator(BoneClothSimulator3D *p_simulator);
	bool is_painting(const BoneClothSimulator3D *p_simulator) const;
	bool is_through() const;
	int32_t forward_3d_gui_input(Camera3D *p_camera, const Ref<InputEvent> &p_event);
	void get_drawing(PackedVector3Array &r_points, PackedColorArray &r_colors, PackedVector3Array &r_brush_lines);

	BoneClothMeshPainter();
};
