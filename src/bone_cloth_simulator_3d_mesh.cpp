#include "bone_cloth_simulator_3d.h"

#include "meshoptimizer/meshoptimizer.h"

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/class_db_singleton.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/skin.hpp>
#include <godot_cpp/templates/hash_map.hpp>
#include <godot_cpp/templates/hash_set.hpp>

#include <algorithm>
#include <cfloat>

using namespace godot;

static constexpr float WELD_DISTANCE = 0.0001f;
static constexpr float PAINT_REACH = 2.0f;
static constexpr float EQUILATERAL_AREA = 0.4330127f;
static constexpr float MAPPING_REACH = 1.5f;
static constexpr float MAPPING_FALLOFF = 3.0f;
static constexpr uint64_t CUSTOM_FORMATS = uint64_t(0xfff) << Mesh::ARRAY_FORMAT_CUSTOM_BASE;

static void read_binds(const Skeleton3D *p_skeleton, const Ref<Skin> &p_skin, LocalVector<int> &r_bones, LocalVector<Transform3D> &r_rests) {
	for (int b = 0; b < p_skin->get_bind_count(); b++) {
		int bone = p_skin->get_bind_bone(b);
		if (bone < 0) {
			bone = p_skeleton->find_bone(p_skin->get_bind_name(b));
		}
		r_bones.push_back(bone);
		r_rests.push_back(bone < 0 ? Transform3D() : p_skeleton->get_bone_global_rest(bone) * p_skin->get_bind_pose(b));
	}
}

static Transform3D get_vertex_rest(const PackedInt32Array &p_bones, const PackedFloat32Array &p_weights, int64_t p_vertex, int64_t p_per_vertex, const LocalVector<Transform3D> &p_rests) {
	Transform3D sum;
	sum.basis = Basis(Vector3(), Vector3(), Vector3());
	bool found = false;
	for (int64_t k = 0; k < p_per_vertex; k++) {
		const int bind = p_bones[p_vertex * p_per_vertex + k];
		const float weight = p_weights[p_vertex * p_per_vertex + k];
		if (weight <= 0.0f || bind < 0 || bind >= int(p_rests.size())) {
			continue;
		}
		sum.basis += p_rests[bind].basis * weight;
		sum.origin += p_rests[bind].origin * weight;
		found = true;
	}
	return found ? sum : Transform3D();
}

static void get_vertex_weights(const PackedInt32Array &p_bones, const PackedFloat32Array &p_weights, int64_t p_vertex, int64_t p_per_vertex, const LocalVector<int> &p_bind_bones, int *r_bones, float *r_weights) {
	LocalVector<int> bones;
	LocalVector<float> weights;
	for (int64_t k = 0; k < p_per_vertex; k++) {
		const int bind = p_bones[p_vertex * p_per_vertex + k];
		const float weight = p_weights[p_vertex * p_per_vertex + k];
		if (weight <= 0.0f || bind < 0 || bind >= int(p_bind_bones.size()) || p_bind_bones[bind] < 0) {
			continue;
		}
		const int64_t at = bones.find(p_bind_bones[bind]);
		if (at >= 0) {
			weights[at] += weight;
		} else {
			bones.push_back(p_bind_bones[bind]);
			weights.push_back(weight);
		}
	}

	float total = 0.0f;
	for (int slot = 0; slot < 4; slot++) {
		int64_t best = -1;
		for (uint32_t i = 0; i < weights.size(); i++) {
			if (weights[i] > 0.0f && (best < 0 || weights[i] > weights[best])) {
				best = i;
			}
		}
		if (best < 0) {
			break;
		}
		r_bones[slot] = bones[best];
		r_weights[slot] = weights[best];
		total += weights[best];
		weights[best] = 0.0f;
	}
	for (int slot = 0; slot < 4; slot++) {
		r_weights[slot] = total > 0.0f ? r_weights[slot] / total : 0.0f;
	}
}

static Dictionary get_surface_lods(const Ref<ArrayMesh> &p_mesh, int p_surface) {
	const Dictionary surface = RenderingServer::get_singleton()->mesh_get_surface(p_mesh->get_rid(), p_surface);
	const Array lods = surface.get("lods", Array());
	// RenderingServer는 버텍스가 65536개 이하인 서피스의 인덱스를 16비트로 저장한다(mesh_surface_get_lods와 같다).
	const bool wide = int64_t(surface.get("vertex_count", 0)) > 65536;
	Dictionary result;
	for (int64_t i = 0; i < lods.size(); i++) {
		const Dictionary lod = lods[i];
		const PackedByteArray data = lod["index_data"];
		PackedInt32Array indices;
		if (wide) {
			indices = data.to_int32_array();
		} else {
			indices.resize(data.size() / 2);
			for (int64_t k = 0; k < indices.size(); k++) {
				indices.set(k, int32_t(data.decode_u16(k * 2)));
			}
		}
		result[lod["edge_length"]] = indices;
	}
	return result;
}

static Vector3i get_cell(const Vector3 &p_position, float p_size) {
	return Vector3i((p_position / p_size).floor());
}

template <typename F>
static void visit_near_cells(const HashMap<Vector3i, LocalVector<uint32_t>> &p_cells, float p_size, const Vector3 &p_position, F p_visit) {
	const Vector3i cell = get_cell(p_position, p_size);
	for (int i = 0; i < 27; i++) {
		const LocalVector<uint32_t> *found = p_cells.getptr(cell + Vector3i(i % 3 - 1, i / 3 % 3 - 1, i / 9 - 1));
		for (uint32_t k = 0; found && k < found->size(); k++) {
			if (p_visit((*found)[k])) {
				return;
			}
		}
	}
}

static int get_paint(const PackedVector4Array &p_paint, const HashMap<Vector3i, LocalVector<uint32_t>> &p_cells, float p_reach, const Vector3 &p_position) {
	int paint = BoneClothSimulator3D::MESH_PAINT_NONE;
	float nearest = p_reach;
	visit_near_cells(p_cells, p_reach, p_position, [&](uint32_t p_index) {
		const Vector4 &point = p_paint[p_index];
		const float distance = p_position.distance_to(Vector3(point.x, point.y, point.z));
		if (distance <= nearest) {
			nearest = distance;
			paint = int(point.w);
		}
		return false;
	});
	return paint;
}

static LocalVector<int> get_unmapped(uint32_t p_count) {
	LocalVector<int> remap;
	remap.resize(p_count);
	for (int &index : remap) {
		index = -1;
	}
	return remap;
}

static void copy_instance_values(const MeshInstance3D *p_from, MeshInstance3D *p_to) {
	HashSet<String> names;
	for (const char *class_name : { "VisualInstance3D", "GeometryInstance3D" }) {
		const TypedArray<Dictionary> list = ClassDBSingleton::get_singleton()->class_get_property_list(class_name, true);
		for (int64_t i = 0; i < list.size(); i++) {
			names.insert(Dictionary(list[i])["name"]);
		}
	}

	const TypedArray<Dictionary> properties = p_from->get_property_list();
	for (int64_t i = 0; i < properties.size(); i++) {
		const Dictionary property = properties[i];
		const String name = property["name"];
		if (!(int64_t(property["usage"]) & PROPERTY_USAGE_STORAGE)) {
			continue;
		}
		if (name.begins_with("surface_material_override/")) {
			const int surface = name.get_slicec('/', 1).to_int();
			p_to->set_surface_override_material(surface, p_from->get_surface_override_material(surface));
		} else if (names.has(name) || name.begins_with("instance_shader_parameters/")) {
			p_to->set(name, p_from->get(name));
		}
	}
}

static void follow_original(const MeshInstance3D *p_original, MeshInstance3D *p_copy, const LocalVector<StringName> &p_parameters) {
	for (int b = 0; b < p_original->get_blend_shape_count(); b++) {
		if (p_copy->get_blend_shape_value(b) != p_original->get_blend_shape_value(b)) {
			p_copy->set_blend_shape_value(b, p_original->get_blend_shape_value(b));
		}
	}
	for (const StringName &name : p_parameters) {
		const Variant value = p_original->get_instance_shader_parameter(name);
		if (p_copy->get_instance_shader_parameter(name) != value) {
			p_copy->set_instance_shader_parameter(name, value);
		}
	}
}

static Quaternion get_triangle_frame(const Vector3i &p_triangle, const LocalVector<Vector3> &p_positions) {
	const Vector3 &a = p_positions[p_triangle.x];
	const Vector3 edge = p_positions[p_triangle.y] - a;
	const Vector3 normal = edge.cross(p_positions[p_triangle.z] - a);
	if (normal.length_squared() < 1e-16f || edge.length_squared() < 1e-12f) {
		return Quaternion(0, 0, 0, 0);
	}
	const Vector3 z = normal.normalized();
	const Vector3 x = edge.normalized();
	return Basis(x, z.cross(x), z).get_rotation_quaternion();
}

static void map_vertex(const Vector3 &p_position, const LocalVector<Vector3> &p_points, const LocalVector<LocalVector<uint32_t>> &p_neighbors, float p_reach, int32_t *r_bones, float *r_weights) {
	uint32_t nearest = 0;
	float nearest_distance = FLT_MAX;
	for (uint32_t i = 0; i < p_points.size(); i++) {
		const float distance = p_position.distance_squared_to(p_points[i]);
		if (distance < nearest_distance) {
			nearest_distance = distance;
			nearest = i;
		}
	}

	int found[4] = { -1, -1, -1, -1 };
	float strengths[4] = { -1.0f, -1.0f, -1.0f, -1.0f };
	HashSet<uint32_t> seen;
	LocalVector<uint32_t> stack;
	stack.push_back(nearest);
	while (!stack.is_empty()) {
		const uint32_t point = stack[stack.size() - 1];
		stack.remove_at(stack.size() - 1);
		if (seen.has(point)) {
			continue;
		}
		seen.insert(point);

		const float distance = p_position.distance_to(p_points[point]);
		if (distance > p_reach) {
			continue;
		}
		const float strength = Math::pow(CLAMP(1.0f - distance / p_reach, 0.0f, 1.0f), MAPPING_FALLOFF);
		int weakest = 0;
		for (int k = 1; k < 4; k++) {
			if (strengths[k] < strengths[weakest]) {
				weakest = k;
			}
		}
		if (strength > strengths[weakest]) {
			found[weakest] = int(point);
			strengths[weakest] = strength;
		}
		for (const uint32_t next : p_neighbors[point]) {
			if (!seen.has(next) && p_position.distance_to(p_points[next]) <= p_reach) {
				stack.push_back(next);
			}
		}
	}

	float total = 0.0f;
	int count = 0;
	for (int k = 0; k < 4; k++) {
		if (found[k] >= 0) {
			total += strengths[k];
			count++;
		}
	}
	for (int k = 0; k < 4; k++) {
		r_bones[k] = MAX(found[k], 0);
		r_weights[k] = found[k] < 0 ? 0.0f : (total > 0.0f ? strengths[k] / total : 1.0f / count);
	}
	if (count == 0) {
		r_bones[0] = int32_t(nearest);
		r_weights[0] = 1.0f;
	}
}

uint32_t BoneClothSimulator3D::MeshPoints::take(const MeshPoints &p_from, uint32_t p_point, LocalVector<int> &r_remap) {
	if (r_remap[p_point] < 0) {
		r_remap[p_point] = int(positions.size());
		positions.push_back(p_from.positions[p_point]);
		fixed.push_back(p_from.fixed[p_point]);
		weights.push_back(p_from.weights[p_point]);
	}
	return uint32_t(r_remap[p_point]);
}

bool BoneClothSimulator3D::_weld_mesh(Skeleton3D *p_skeleton, MeshPoints &r_points, LocalVector<LocalVector<uint32_t>> &r_to_points) const {
	const MeshInstance3D *mesh_node = Object::cast_to<MeshInstance3D>(get_node_or_null(mesh_instance));
	const Ref<ArrayMesh> mesh = mesh_node ? Ref<ArrayMesh>(mesh_node->get_mesh()) : Ref<ArrayMesh>();
	if (mesh.is_null() || mesh_node->get_skin().is_null()) {
		return false;
	}

	LocalVector<int> bind_bones;
	LocalVector<Transform3D> binds;
	read_binds(p_skeleton, mesh_node->get_skin(), bind_bones, binds);

	const float weld = WELD_DISTANCE * units_per_meter;
	HashMap<Vector3i, uint32_t> welded;
	r_to_points.resize(mesh->get_surface_count());
	for (int s = 0; s < mesh->get_surface_count(); s++) {
		if (mesh->surface_get_primitive_type(s) != Mesh::PRIMITIVE_TRIANGLES) {
			continue;
		}

		const Array arrays = mesh->surface_get_arrays(s);
		const PackedVector3Array vertices = arrays[Mesh::ARRAY_VERTEX];
		const PackedInt32Array bones = arrays[Mesh::ARRAY_BONES];
		const PackedFloat32Array weights = arrays[Mesh::ARRAY_WEIGHTS];
		PackedInt32Array indices = arrays[Mesh::ARRAY_INDEX];
		if (vertices.is_empty() || bones.size() != weights.size() || bones.size() % vertices.size() != 0) {
			continue;
		}
		if (indices.is_empty()) {
			indices.resize(vertices.size());
			for (int64_t i = 0; i < vertices.size(); i++) {
				indices.set(i, int32_t(i));
			}
		}

		const int64_t per_vertex = bones.size() / vertices.size();
		LocalVector<uint32_t> &to_point = r_to_points[s];
		to_point.resize(vertices.size());
		for (int64_t v = 0; v < vertices.size(); v++) {
			// get_vertex_rest(...).xform()과 수식은 같지만 반올림이 달라서, 바꾸면 용접되는 점과 움직임이 달라진다.
			Vector3 position;
			for (int64_t k = 0; k < per_vertex; k++) {
				const int bind = bones[v * per_vertex + k];
				const float weight = weights[v * per_vertex + k];
				if (weight <= 0.0f || bind < 0 || bind >= int(binds.size())) {
					continue;
				}
				position += binds[bind].xform(vertices[v]) * weight;
			}

			const Vector3i key = Vector3i((position / weld).round());
			const uint32_t *found = welded.getptr(key);
			if (found) {
				to_point[v] = *found;
				continue;
			}
			to_point[v] = r_points.positions.size();
			welded.insert(key, to_point[v]);
			r_points.positions.push_back(position);
			MeshWeights point_weights;
			get_vertex_weights(bones, weights, v, per_vertex, bind_bones, point_weights.bones, point_weights.weights);
			r_points.weights.push_back(point_weights);
		}

		for (int64_t i = 0; i + 2 < indices.size(); i += 3) {
			const uint32_t a = to_point[indices[i]];
			const uint32_t b = to_point[indices[i + 1]];
			const uint32_t c = to_point[indices[i + 2]];
			if (a != b && b != c && a != c) {
				r_points.indices.push_back(a);
				r_points.indices.push_back(b);
				r_points.indices.push_back(c);
			}
		}
	}
	for (uint32_t p = 0; p < r_points.positions.size(); p++) {
		r_points.fixed.push_back(false);
	}
	return !r_points.indices.is_empty();
}

void BoneClothSimulator3D::_read_paint(const LocalVector<Vector3> &p_positions, float p_units, LocalVector<int> &r_paints) const {
	const float reach = MAX(mesh_point_spacing, mesh_paint_spacing) * p_units * PAINT_REACH;
	HashMap<Vector3i, LocalVector<uint32_t>> cells;
	for (int64_t i = 0; i < mesh_paint.size(); i++) {
		const Vector4 &point = mesh_paint[i];
		cells[get_cell(Vector3(point.x, point.y, point.z), reach)].push_back(uint32_t(i));
	}
	r_paints.resize(p_positions.size());
	for (uint32_t p = 0; p < p_positions.size(); p++) {
		r_paints[p] = get_paint(mesh_paint, cells, reach, p_positions[p]);
	}
}

bool BoneClothSimulator3D::_read_mesh(Skeleton3D *p_skeleton, MeshPoints &r_points, LocalVector<LocalVector<bool>> &r_cloth) const {
	LocalVector<LocalVector<uint32_t>> to_points;
	if (!_weld_mesh(p_skeleton, r_points, to_points)) {
		return false;
	}

	const float reach = mesh_point_spacing * units_per_meter;
	LocalVector<int> paints;
	_read_paint(r_points.positions, units_per_meter, paints);
	HashMap<Vector3i, LocalVector<uint32_t>> free_cells;
	for (uint32_t p = 0; p < r_points.positions.size(); p++) {
		// 칠하지 않은 점도 움직이는 점의 삼각형에 걸려 프록시에 들어오면 몸에 붙어 있어야 한다.
		r_points.fixed[p] = paints[p] != MESH_PAINT_MOVE;
		if (!r_points.fixed[p]) {
			free_cells[get_cell(r_points.positions[p], reach)].push_back(p);
		}
	}
	LocalVector<bool> near;
	near.resize(r_points.positions.size());
	for (uint32_t p = 0; p < r_points.positions.size(); p++) {
		near[p] = paints[p] == MESH_PAINT_MOVE;
		if (paints[p] == MESH_PAINT_FIXED) {
			visit_near_cells(free_cells, reach, r_points.positions[p], [&](uint32_t p_other) {
				near[p] = r_points.positions[p].distance_to(r_points.positions[p_other]) <= reach;
				return near[p];
			});
		}
	}

	LocalVector<int> remap = get_unmapped(r_points.positions.size());
	MeshPoints kept;
	for (uint32_t i = 0; i < r_points.indices.size(); i += 3) {
		if (!near[r_points.indices[i]] && !near[r_points.indices[i + 1]] && !near[r_points.indices[i + 2]]) {
			continue;
		}
		for (int e = 0; e < 3; e++) {
			kept.indices.push_back(kept.take(r_points, r_points.indices[i + e], remap));
		}
	}
	r_points = kept;

	r_cloth.resize(to_points.size());
	for (uint32_t s = 0; s < to_points.size(); s++) {
		r_cloth[s].resize(to_points[s].size());
		for (uint32_t v = 0; v < to_points[s].size(); v++) {
			r_cloth[s][v] = remap[to_points[s][v]] >= 0;
		}
	}
	return !r_points.indices.is_empty();
}

void BoneClothSimulator3D::_reduce_mesh(MeshPoints &r_points) const {
	float area = 0.0f;
	for (uint32_t i = 0; i < r_points.indices.size(); i += 3) {
		const Vector3 &a = r_points.positions[r_points.indices[i]];
		area += (r_points.positions[r_points.indices[i + 1]] - a).cross(r_points.positions[r_points.indices[i + 2]] - a).length() * 0.5f;
	}

	const float spacing = mesh_point_spacing * units_per_meter;
	const float triangle_area = spacing * spacing * EQUILATERAL_AREA;
	const size_t target = MIN(size_t(area / triangle_area) * 3, size_t(r_points.indices.size()));

	LocalVector<uint32_t> reduced;
	reduced.resize(r_points.indices.size());
	const size_t count = meshopt_simplify(reduced.ptr(), r_points.indices.ptr(), r_points.indices.size(), &r_points.positions[0].x, r_points.positions.size(), sizeof(Vector3), target, spacing, meshopt_SimplifyErrorAbsolute | meshopt_SimplifyRegularize, nullptr);

	LocalVector<int> remap = get_unmapped(r_points.positions.size());
	MeshPoints compact;
	for (size_t i = 0; i < count; i++) {
		compact.indices.push_back(compact.take(r_points, reduced[i], remap));
	}
	r_points = compact;
}

static uint32_t find_root(LocalVector<uint32_t> &r_roots, uint32_t p_index) {
	while (r_roots[p_index] != p_index) {
		r_roots[p_index] = r_roots[r_roots[p_index]];
		p_index = r_roots[p_index];
	}
	return p_index;
}

void BoneClothSimulator3D::_join_pieces(MeshPoints &r_points) const {
	const uint32_t count = r_points.positions.size();
	LocalVector<uint32_t> roots;
	roots.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		roots[i] = i;
	}
	for (uint32_t i = 0; i < r_points.indices.size(); i += 3) {
		for (int e = 1; e < 3; e++) {
			roots[find_root(roots, r_points.indices[i])] = find_root(roots, r_points.indices[i + e]);
		}
	}

	for (uint32_t i = 0; i < count; i++) {
		roots[i] = find_root(roots, i);
	}
	LocalVector<uint32_t> sizes;
	sizes.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		sizes[i] = 0;
	}
	for (uint32_t i = 0; i < count; i++) {
		sizes[roots[i]]++;
	}
	LocalVector<uint32_t> order;
	for (uint32_t i = 0; i < count; i++) {
		order.push_back(i);
	}
	std::sort(order.ptr(), order.ptr() + count, [&](uint32_t p_a, uint32_t p_b) {
		const uint32_t root_a = roots[p_a];
		const uint32_t root_b = roots[p_b];
		return sizes[root_a] != sizes[root_b] ? sizes[root_a] > sizes[root_b] : (root_a != root_b ? root_a < root_b : p_a < p_b);
	});

	const float radius = mesh_point_spacing * units_per_meter;
	LocalVector<uint32_t> into;
	into.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		into[i] = i;
	}
	LocalVector<uint32_t> kept;
	for (uint32_t start = 0; start < count;) {
		uint32_t end = start;
		while (end < count && roots[order[end]] == roots[order[start]]) {
			end++;
		}
		for (uint32_t i = start; i < end; i++) {
			const uint32_t point = order[i];
			float nearest = radius;
			for (const uint32_t other : kept) {
				const float distance = r_points.positions[point].distance_to(r_points.positions[other]);
				if (distance <= nearest) {
					nearest = distance;
					into[point] = other;
				}
			}
		}
		for (uint32_t i = start; i < end; i++) {
			const uint32_t point = order[i];
			if (into[point] == point) {
				kept.push_back(point);
			} else {
				r_points.fixed[into[point]] = r_points.fixed[into[point]] || r_points.fixed[point];
			}
		}
		start = end;
	}

	LocalVector<int> remap = get_unmapped(count);
	MeshPoints joined;
	for (uint32_t i = 0; i < count; i++) {
		if (into[i] == i) {
			joined.take(r_points, i, remap);
		}
	}

	HashSet<Vector3i> triangles;
	for (uint32_t i = 0; i < r_points.indices.size(); i += 3) {
		uint32_t corners[3];
		for (int e = 0; e < 3; e++) {
			corners[e] = uint32_t(remap[into[r_points.indices[i + e]]]);
		}
		uint32_t sorted[3] = { corners[0], corners[1], corners[2] };
		std::sort(sorted, sorted + 3);
		const Vector3i key(sorted[0], sorted[1], sorted[2]);
		if (sorted[0] == sorted[1] || sorted[1] == sorted[2] || triangles.has(key)) {
			continue;
		}
		triangles.insert(key);
		for (const uint32_t corner : corners) {
			joined.indices.push_back(corner);
		}
	}
	r_points = joined;
}

void BoneClothSimulator3D::_grow_mesh_tree(const MeshPoints &p_points, const LocalVector<LocalVector<uint32_t>> &p_neighbors, LocalVector<int> &r_parents) const {
	const uint32_t count = p_points.positions.size();
	r_parents.resize(count);
	LocalVector<uint8_t> marks;
	marks.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		r_parents[i] = -1;
		marks[i] = 0;
	}

	struct Next {
		float distance = 0.0f;
		uint32_t point = 0;

		bool operator<(const Next &p_other) const {
			return distance < p_other.distance;
		}
	};

	LocalVector<Next> next;
	for (uint32_t i = 0; i < count; i++) {
		if (p_points.fixed[i]) {
			next.push_back({ 0.0f, i });
		}
	}

	while (!next.is_empty()) {
		for (const Next &entry : next) {
			const uint32_t point = entry.point;
			if (p_points.fixed[point]) {
				continue;
			}

			const Vector3 &position = p_points.positions[point];
			float best_cost = FLT_MAX;
			for (const uint32_t other : p_neighbors[point]) {
				if (marks[other] == 0) {
					continue;
				}

				const Vector3 &other_position = p_points.positions[other];
				const float cost = p_points.fixed[other] ? position.distance_to(other_position) : (other_position - position).angle_to(p_points.positions[r_parents[other]] - other_position);
				if (cost < best_cost) {
					best_cost = cost;
					r_parents[point] = int(other);
				}
			}
			// 1은 이번 단에서 부모를 찾은 점이라 같은 단의 다음 점이 부모로 삼을 수 있다. Magica도 같다.
			if (r_parents[point] >= 0) {
				marks[point] = 1;
			}
		}

		for (const Next &entry : next) {
			marks[entry.point] = 2;
		}

		HashMap<uint32_t, float> found;
		for (const Next &entry : next) {
			for (const uint32_t other : p_neighbors[entry.point]) {
				if (marks[other] != 0) {
					continue;
				}
				const float distance = p_points.positions[entry.point].distance_to(p_points.positions[other]);
				const float *known = found.getptr(other);
				if (!known || distance < *known) {
					found[other] = distance;
				}
			}
		}

		next.clear();
		for (const KeyValue<uint32_t, float> &entry : found) {
			next.push_back({ entry.value, entry.key });
		}
		next.sort();
	}
}

static void find_edges(const LocalVector<uint32_t> &p_indices, uint32_t p_count, LocalVector<LocalVector<uint32_t>> &r_neighbors, LocalVector<uint64_t> &r_edges) {
	r_neighbors.resize(p_count);
	HashSet<uint64_t> found;
	for (uint32_t i = 0; i < p_indices.size(); i += 3) {
		for (int e = 0; e < 3; e++) {
			const uint32_t a = p_indices[i + e];
			const uint32_t b = p_indices[i + (e + 1) % 3];
			if (found.has(pack_edge(a, b))) {
				continue;
			}
			found.insert(pack_edge(a, b));
			r_edges.push_back(pack_edge(a, b));
			r_neighbors[a].push_back(b);
			r_neighbors[b].push_back(a);
		}
	}
}

static float measure_tree(const LocalVector<Vector3> &p_positions, const LocalVector<bool> &p_fixed, const LocalVector<int> &p_parents, LocalVector<LocalVector<uint32_t>> &r_children, LocalVector<float> &r_lengths, LocalVector<uint32_t> &r_heights) {
	const uint32_t count = p_positions.size();
	r_children.resize(count);
	r_lengths.resize(count);
	r_heights.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		r_lengths[i] = 0.0f;
		r_heights[i] = 0;
		if (p_parents[i] >= 0) {
			r_children[p_parents[i]].push_back(i);
		}
	}

	LocalVector<uint32_t> order;
	for (uint32_t i = 0; i < count; i++) {
		if (p_fixed[i]) {
			order.push_back(i);
		}
	}
	for (uint32_t i = 0; i < order.size(); i++) {
		for (const uint32_t child : r_children[order[i]]) {
			r_lengths[child] = r_lengths[order[i]] + p_positions[child].distance_to(p_positions[order[i]]);
			order.push_back(child);
		}
	}
	float longest = 0.0f;
	for (int64_t i = int64_t(order.size()) - 1; i >= 0; i--) {
		const uint32_t point = order[i];
		longest = MAX(longest, r_lengths[point]);
		if (p_parents[point] >= 0) {
			r_heights[p_parents[point]] = MAX(r_heights[p_parents[point]], r_heights[point] + 1);
		}
	}
	return longest;
}

void BoneClothSimulator3D::_build_mesh_chains(const MeshPoints &p_points, const LocalVector<int> &p_parents, LocalVector<int> &r_refs, LocalVector<JointRef> &r_joint_refs) {
	const uint32_t count = p_points.positions.size();
	LocalVector<LocalVector<uint32_t>> children;
	LocalVector<float> tree_length;
	LocalVector<uint32_t> heights;
	const float longest = measure_tree(p_points.positions, p_points.fixed, p_parents, children, tree_length, heights);

	r_refs = get_unmapped(count);
	const auto add_joint = [&](Chain &r_chain, uint32_t p_point) {
		Joint joint;
		joint.mesh_point = r_refs[p_point];
		joint.rest_location = p_points.positions[p_point];
		joint.display_location = joint.rest_location;
		joint.length_rate = longest > 0.0f ? tree_length[p_point] / longest : 0.0f;
		r_chain.joints.push_back(joint);
	};

	struct Start {
		uint32_t point = 0;
		uint32_t first = 0;
		int parent_chain = -1;
		uint32_t parent_joint = 0;
	};
	LocalVector<Start> starts;
	for (uint32_t i = 0; i < count; i++) {
		if (p_points.fixed[i]) {
			starts.push_back({ i, i, -1, 0 });
		}
	}

	for (uint32_t s = 0; s < starts.size(); s++) {
		const Start start = starts[s];
		const uint32_t c = mesh_chains.size();
		mesh_chains.push_back(Chain());
		mesh_chains[c].parent_chain = start.parent_chain;
		mesh_chains[c].parent_joint = start.parent_joint;
		if (start.parent_chain >= 0) {
			add_joint(mesh_chains[c], start.point);
			mesh_chains[start.parent_chain].joints[start.parent_joint].branched = true;
		}

		uint32_t point = start.first;
		while (true) {
			r_refs[point] = int(r_joint_refs.size());
			r_joint_refs.push_back({ c, mesh_chains[c].joints.size() });
			add_joint(mesh_chains[c], point);
			if (children[point].is_empty()) {
				break;
			}

			uint32_t next = children[point][0];
			for (const uint32_t child : children[point]) {
				if (heights[child] > heights[next]) {
					next = child;
				}
			}
			for (const uint32_t child : children[point]) {
				if (child != next) {
					starts.push_back({ point, child, int(c), mesh_chains[c].joints.size() - 1 });
				}
			}
			point = next;
		}
	}
}

void BoneClothSimulator3D::_build_mesh_links(const MeshPoints &p_points, const LocalVector<int> &p_parents, const LocalVector<uint64_t> &p_edges, const LocalVector<int> &p_refs, const LocalVector<JointRef> &p_joint_refs) {
	for (const uint64_t edge : p_edges) {
		const uint32_t a = uint32_t(edge >> 32);
		const uint32_t b = uint32_t(edge & 0xffffffffu);
		if (p_refs[a] < 0 || p_refs[b] < 0 || (p_points.fixed[a] && p_points.fixed[b]) || p_parents[a] == int(b) || p_parents[b] == int(a)) {
			continue;
		}

		Link link;
		link.a = p_joint_refs[p_refs[a]];
		link.b = p_joint_refs[p_refs[b]];
		link.length = p_points.positions[a].distance_to(p_points.positions[b]);
		links.push_back(link);
	}

	bend_joints = p_joint_refs;
	LocalVector<Vector3i> triangles;
	for (uint32_t i = 0; i < p_points.indices.size(); i += 3) {
		const int a = p_refs[p_points.indices[i]];
		const int b = p_refs[p_points.indices[i + 1]];
		const int c = p_refs[p_points.indices[i + 2]];
		if (a >= 0 && b >= 0 && c >= 0) {
			int sorted[3] = { a, b, c };
			std::sort(sorted, sorted + 3);
			triangles.push_back(Vector3i(sorted[0], sorted[1], sorted[2]));
		}
	}
	_add_bends(triangles);
}

void BoneClothSimulator3D::_build_mesh_points(Skeleton3D *p_skeleton, const MeshPoints &p_points, const LocalVector<uint64_t> &p_edges, const LocalVector<int> &p_refs, const LocalVector<JointRef> &p_joint_refs, const LocalVector<LocalVector<bool>> &p_cloth) {
	const uint32_t reached = p_joint_refs.size();
	mesh_copy.point_joints = p_joint_refs;
	mesh_point_weights.resize(reached);
	mesh_poses.resize(reached);
	LocalVector<Vector3> rests;
	rests.resize(reached);
	for (uint32_t i = 0; i < p_points.positions.size(); i++) {
		if (p_refs[i] >= 0) {
			mesh_point_weights[p_refs[i]] = p_points.weights[i];
			rests[p_refs[i]] = p_points.positions[i];
		}
	}

	mesh_triangles.clear();
	mesh_triangle_rests.clear();
	for (uint32_t i = 0; i < p_points.indices.size(); i += 3) {
		const Vector3i triangle(p_refs[p_points.indices[i]], p_refs[p_points.indices[i + 1]], p_refs[p_points.indices[i + 2]]);
		if (triangle.x < 0 || triangle.y < 0 || triangle.z < 0) {
			continue;
		}
		const Quaternion frame = get_triangle_frame(triangle, rests);
		if (frame.length_squared() > 0.0f) {
			mesh_triangles.push_back(triangle);
			mesh_triangle_rests.push_back(frame.inverse());
		}
	}

	mesh_skin_bones.clear();
	for (const MeshWeights &weights : mesh_point_weights) {
		for (const int bone : weights.bones) {
			if (bone >= 0 && !mesh_skin_bones.has(bone)) {
				mesh_skin_bones.push_back(bone);
			}
		}
	}
	mesh_skins.resize(p_skeleton->get_bone_count());

	LocalVector<LocalVector<uint32_t>> point_neighbors;
	point_neighbors.resize(reached);
	float edge_sum = 0.0f;
	uint32_t edge_count = 0;
	for (const uint64_t edge : p_edges) {
		const int a = p_refs[uint32_t(edge >> 32)];
		const int b = p_refs[uint32_t(edge & 0xffffffffu)];
		if (a >= 0 && b >= 0) {
			point_neighbors[a].push_back(uint32_t(b));
			point_neighbors[b].push_back(uint32_t(a));
			edge_sum += rests[a].distance_to(rests[b]);
			edge_count++;
		}
	}
	if (edge_count > 0) {
		_make_mesh_copy(p_skeleton, rests, point_neighbors, edge_sum / float(edge_count) * MAPPING_REACH, p_cloth);
	}
}

void BoneClothSimulator3D::_build_mesh(Skeleton3D *p_skeleton) {
	_clear_mesh_copy();
	mesh_chains.clear();
	links.clear();
	bend_joints.clear();
	bends.clear();

	MeshPoints points;
	LocalVector<LocalVector<bool>> cloth;
	if (!_read_mesh(p_skeleton, points, cloth)) {
		return;
	}
	_reduce_mesh(points);
	_join_pieces(points);

	LocalVector<LocalVector<uint32_t>> neighbors;
	LocalVector<uint64_t> edges;
	find_edges(points.indices, points.positions.size(), neighbors, edges);
	LocalVector<int> parents;
	_grow_mesh_tree(points, neighbors, parents);

	LocalVector<int> refs;
	LocalVector<JointRef> joint_refs;
	_build_mesh_chains(points, parents, refs, joint_refs);
	_build_mesh_links(points, parents, edges, refs, joint_refs);
	_build_mesh_points(p_skeleton, points, edges, refs, joint_refs, cloth);
}

void BoneClothSimulator3D::_make_mesh_copy(Skeleton3D *p_skeleton, const LocalVector<Vector3> &p_rests, const LocalVector<LocalVector<uint32_t>> &p_neighbors, float p_weight_length, const LocalVector<LocalVector<bool>> &p_cloth) {
	MeshInstance3D *original = Object::cast_to<MeshInstance3D>(get_node_or_null(mesh_instance));
	const Ref<ArrayMesh> mesh = original->get_mesh();
	const Ref<Skin> original_skin = original->get_skin();
	LocalVector<int> bind_bones;
	LocalVector<Transform3D> binds;
	read_binds(p_skeleton, original_skin, bind_bones, binds);
	const bool relative = mesh->get_blend_shape_mode() == Mesh::BLEND_SHAPE_MODE_RELATIVE;

	Ref<ArrayMesh> copy_mesh;
	copy_mesh.instantiate();
	for (int b = 0; b < mesh->get_blend_shape_count(); b++) {
		copy_mesh->add_blend_shape(mesh->get_blend_shape_name(b));
	}
	copy_mesh->set_blend_shape_mode(mesh->get_blend_shape_mode());

	LocalVector<int> follow_binds;
	LocalVector<int> follows;
	follows.resize(binds.size());
	for (int &follow : follows) {
		follow = -1;
	}
	for (int s = 0; s < mesh->get_surface_count(); s++) {
		Array arrays = mesh->surface_get_arrays(s);
		PackedVector3Array vertices = arrays[Mesh::ARRAY_VERTEX];
		PackedVector3Array normals = arrays[Mesh::ARRAY_NORMAL];
		PackedFloat32Array tangents = arrays[Mesh::ARRAY_TANGENT];
		const PackedInt32Array bones = arrays[Mesh::ARRAY_BONES];
		const PackedFloat32Array weights = arrays[Mesh::ARRAY_WEIGHTS];
		const int64_t count = vertices.size();
		const int64_t per_vertex = count > 0 && bones.size() == weights.size() && bones.size() % count == 0 ? bones.size() / count : 0;
		const int64_t slots = MAX(per_vertex, int64_t(4));
		const bool has_cloth = s < int(p_cloth.size()) && int64_t(p_cloth[s].size()) == count;

		LocalVector<Transform3D> rests;
		rests.resize(count);
		PackedInt32Array copy_bones;
		PackedFloat32Array copy_weights;
		copy_bones.resize(count * slots);
		copy_weights.resize(count * slots);
		copy_bones.fill(0);
		copy_weights.fill(0.0f);
		for (int64_t v = 0; v < count; v++) {
			if (!has_cloth || !p_cloth[s][v]) {
				for (int64_t k = 0; k < per_vertex; k++) {
					const int bind = bones[v * per_vertex + k];
					const float weight = weights[v * per_vertex + k];
					if (weight <= 0.0f || bind < 0 || bind >= int(binds.size()) || bind_bones[bind] < 0) {
						continue;
					}
					if (follows[bind] < 0) {
						follows[bind] = int(p_rests.size() + follow_binds.size());
						follow_binds.push_back(bind);
					}
					copy_bones.set(v * slots + k, follows[bind]);
					copy_weights.set(v * slots + k, weight);
				}
				continue;
			}

			rests[v] = get_vertex_rest(bones, weights, v, per_vertex, binds);
			vertices.set(v, rests[v].xform(vertices[v]));
			if (normals.size() == count) {
				normals.set(v, rests[v].basis.xform(normals[v]).normalized());
			}
			if (tangents.size() == count * 4) {
				const Vector3 tangent = rests[v].basis.xform(Vector3(tangents[v * 4], tangents[v * 4 + 1], tangents[v * 4 + 2])).normalized();
				tangents.set(v * 4, tangent.x);
				tangents.set(v * 4 + 1, tangent.y);
				tangents.set(v * 4 + 2, tangent.z);
			}
			map_vertex(vertices[v], p_rests, p_neighbors, p_weight_length, copy_bones.ptrw() + v * slots, copy_weights.ptrw() + v * slots);
		}
		arrays[Mesh::ARRAY_VERTEX] = vertices;
		if (normals.size() == count) {
			arrays[Mesh::ARRAY_NORMAL] = normals;
		}
		if (tangents.size() == count * 4) {
			arrays[Mesh::ARRAY_TANGENT] = tangents;
		}
		arrays[Mesh::ARRAY_BONES] = copy_bones;
		arrays[Mesh::ARRAY_WEIGHTS] = copy_weights;

		TypedArray<Array> blends = mesh->surface_get_blend_shape_arrays(s);
		for (int b = 0; b < blends.size(); b++) {
			Array blend = blends[b];
			PackedVector3Array blend_vertices = blend[Mesh::ARRAY_VERTEX];
			PackedVector3Array blend_normals = blend[Mesh::ARRAY_NORMAL];
			PackedFloat32Array blend_tangents = blend[Mesh::ARRAY_TANGENT];
			for (int64_t v = 0; v < blend_vertices.size() && v < count; v++) {
				// RELATIVE의 BlendShape는 위치의 차이라서 회전만 적용한다. skeleton.glsl이 기본 위치에 그대로 더한다.
				blend_vertices.set(v, relative ? rests[v].basis.xform(blend_vertices[v]) : rests[v].xform(blend_vertices[v]));
			}
			for (int64_t v = 0; v < blend_normals.size() && v < count; v++) {
				blend_normals.set(v, rests[v].basis.xform(blend_normals[v]));
			}
			for (int64_t v = 0; v * 4 + 2 < blend_tangents.size() && v < count; v++) {
				const Vector3 tangent = rests[v].basis.xform(Vector3(blend_tangents[v * 4], blend_tangents[v * 4 + 1], blend_tangents[v * 4 + 2]));
				blend_tangents.set(v * 4, tangent.x);
				blend_tangents.set(v * 4 + 1, tangent.y);
				blend_tangents.set(v * 4 + 2, tangent.z);
			}
			blend[Mesh::ARRAY_VERTEX] = blend_vertices;
			if (!blend_normals.is_empty()) {
				blend[Mesh::ARRAY_NORMAL] = blend_normals;
			}
			if (!blend_tangents.is_empty()) {
				blend[Mesh::ARRAY_TANGENT] = blend_tangents;
			}
			blends[b] = blend;
		}

		copy_mesh->add_surface_from_arrays(mesh->surface_get_primitive_type(s), arrays, blends, get_surface_lods(mesh, s), BitField<Mesh::ArrayFormat>(int64_t(mesh->surface_get_format(s)) & int64_t(CUSTOM_FORMATS | Mesh::ARRAY_FLAG_USE_8_BONE_WEIGHTS)));
		copy_mesh->surface_set_material(s, mesh->surface_get_material(s));
		copy_mesh->surface_set_name(s, mesh->surface_get_name(s));
	}

	Skeleton3D *copy_skeleton = memnew(Skeleton3D);
	copy_skeleton->set_name("BoneClothPoints");
	Ref<Skin> skin;
	skin.instantiate();
	for (uint32_t i = 0; i < p_rests.size(); i++) {
		copy_skeleton->add_bone("point_" + itos(i));
		copy_skeleton->set_bone_rest(i, Transform3D(Basis(), p_rests[i]));
		copy_skeleton->set_bone_pose_position(i, p_rests[i]);
		skin->add_bind(i, Transform3D(Basis(), -p_rests[i]));
	}
	for (const int bind : follow_binds) {
		const int bone = copy_skeleton->get_bone_count();
		copy_skeleton->add_bone(p_skeleton->get_bone_name(bind_bones[bind]));
		skin->add_bind(bone, original_skin->get_bind_pose(bind));
		mesh_copy.follow_bones.push_back(bind_bones[bind]);
	}

	MeshInstance3D *copy = memnew(MeshInstance3D);
	copy->set_name("BoneClothMesh");
	copy->set_mesh(copy_mesh);
	copy->set_skin(skin);
	copy->set_skeleton_path(NodePath(".."));
	copy_instance_values(original, copy);
	copy_skeleton->add_child(copy);

	const TypedArray<Dictionary> parameters = RenderingServer::get_singleton()->instance_geometry_get_shader_parameter_list(original->get_instance());
	for (int64_t i = 0; i < parameters.size(); i++) {
		mesh_copy.instance_parameters.push_back(Dictionary(parameters[i])["name"]);
	}
	original->add_child(copy_skeleton, false, Node::INTERNAL_MODE_BACK);

	mesh_copy.original = ObjectID(original->get_instance_id());
	mesh_copy.point_skeleton = ObjectID(copy_skeleton->get_instance_id());
	mesh_copy.mesh = ObjectID(copy->get_instance_id());
	mesh_copy.skeleton = ObjectID(p_skeleton->get_instance_id());
	_follow_skeleton();
	original->connect("visibility_changed", callable_mp(this, &BoneClothSimulator3D::_refresh_mesh_copy));
	p_skeleton->connect("skeleton_updated", callable_mp(this, &BoneClothSimulator3D::_follow_skeleton));
	_show_mesh_copy(true);
	set_process_internal(true);
}

void BoneClothSimulator3D::_follow_skeleton() {
	Skeleton3D *skeleton = Object::cast_to<Skeleton3D>(ObjectDB::get_instance(mesh_copy.skeleton));
	Skeleton3D *copy_skeleton = Object::cast_to<Skeleton3D>(ObjectDB::get_instance(mesh_copy.point_skeleton));
	if (!skeleton || !copy_skeleton) {
		return;
	}
	const int start = copy_skeleton->get_bone_count() - int(mesh_copy.follow_bones.size());
	for (uint32_t i = 0; i < mesh_copy.follow_bones.size(); i++) {
		copy_skeleton->set_bone_pose(start + int(i), skeleton->get_bone_global_pose(mesh_copy.follow_bones[i]));
	}
}

void BoneClothSimulator3D::_clear_mesh_copy() {
	MeshInstance3D *original = Object::cast_to<MeshInstance3D>(ObjectDB::get_instance(mesh_copy.original));
	if (original) {
		const Callable refresh = callable_mp(this, &BoneClothSimulator3D::_refresh_mesh_copy);
		if (original->is_connected("visibility_changed", refresh)) {
			original->disconnect("visibility_changed", refresh);
		}
		RenderingServer::get_singleton()->instance_set_visible(original->get_instance(), original->is_visible_in_tree());
	}
	Skeleton3D *skeleton = Object::cast_to<Skeleton3D>(ObjectDB::get_instance(mesh_copy.skeleton));
	const Callable follow = callable_mp(this, &BoneClothSimulator3D::_follow_skeleton);
	if (skeleton && skeleton->is_connected("skeleton_updated", follow)) {
		skeleton->disconnect("skeleton_updated", follow);
	}

	Node *copy_skeleton = Object::cast_to<Node>(ObjectDB::get_instance(mesh_copy.point_skeleton));
	if (copy_skeleton) {
		if (copy_skeleton->get_parent()) {
			copy_skeleton->get_parent()->remove_child(copy_skeleton);
		}
		memdelete(copy_skeleton);
	}

	mesh_copy = MeshCopy();
	set_process_internal(false);
}

void BoneClothSimulator3D::_show_mesh_copy(bool p_shown) {
	MeshInstance3D *original = Object::cast_to<MeshInstance3D>(ObjectDB::get_instance(mesh_copy.original));
	MeshInstance3D *copy = Object::cast_to<MeshInstance3D>(ObjectDB::get_instance(mesh_copy.mesh));
	if (!original || !copy) {
		return;
	}

	mesh_copy.shown = p_shown;
	copy->set_visible(p_shown);
	RenderingServer::get_singleton()->instance_set_visible(original->get_instance(), original->is_visible_in_tree() && !p_shown);
}

void BoneClothSimulator3D::_refresh_mesh_copy() {
	_show_mesh_copy(mesh_copy.shown);
}

Transform3D BoneClothSimulator3D::_get_point_skin(const MeshWeights &p_weights, const LocalVector<Transform3D> &p_skins) {
	Transform3D sum;
	sum.basis = Basis(Vector3(), Vector3(), Vector3());
	bool found = false;
	for (int k = 0; k < 4; k++) {
		const int bone = p_weights.bones[k];
		if (bone < 0 || bone >= int(p_skins.size()) || p_weights.weights[k] <= 0.0f) {
			continue;
		}
		sum.basis += p_skins[bone].basis * p_weights.weights[k];
		sum.origin += p_skins[bone].origin * p_weights.weights[k];
		found = true;
	}
	return found ? sum : Transform3D();
}

void BoneClothSimulator3D::_read_mesh_pose(Skeleton3D *p_skeleton) {
	for (const int bone : mesh_skin_bones) {
		mesh_skins[bone] = p_skeleton->get_bone_global_pose(bone) * p_skeleton->get_bone_global_rest(bone).affine_inverse();
	}

	for (uint32_t i = 0; i < mesh_copy.point_joints.size(); i++) {
		const Transform3D skin = _get_point_skin(mesh_point_weights[i], mesh_skins);
		mesh_poses[i] = Transform3D(skin.basis.orthonormalized(), skin.xform(_get_joint(mesh_copy.point_joints[i]).rest_location));
	}

	for (Chain &chain : mesh_chains) {
		for (Joint &joint : chain.joints) {
			const Transform3D &pose = mesh_poses[joint.mesh_point];
			joint.current_pose_location = pose.origin;
			joint.animated_location = pose.origin;
			joint.pose_basis = pose.basis;
			joint.animated_basis = pose.basis;
		}
	}
}

void BoneClothSimulator3D::_write_mesh(float p_weight) {
	Skeleton3D *copy_skeleton = Object::cast_to<Skeleton3D>(ObjectDB::get_instance(mesh_copy.point_skeleton));
	if (!copy_skeleton) {
		return;
	}

	const uint32_t count = mesh_copy.point_joints.size();
	LocalVector<Vector3> &positions = mesh_copy.positions;
	LocalVector<Quaternion> &turns = mesh_copy.turns;
	positions.resize(count);
	turns.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		positions[i] = _get_joint(mesh_copy.point_joints[i]).display_location;
		turns[i] = Quaternion(0, 0, 0, 0);
	}

	for (uint32_t t = 0; t < mesh_triangles.size(); t++) {
		const Quaternion frame = get_triangle_frame(mesh_triangles[t], positions);
		if (frame.length_squared() <= 0.0f) {
			continue;
		}
		const Quaternion turn = frame * mesh_triangle_rests[t];
		for (int corner = 0; corner < 3; corner++) {
			Quaternion &sum = turns[mesh_triangles[t][corner]];
			sum += sum.dot(turn) < 0.0f ? -turn : turn;
		}
	}

	for (uint32_t i = 0; i < count; i++) {
		Transform3D pose(Basis(turns[i].length_squared() > 0.0f ? turns[i].normalized() : Quaternion()), positions[i]);
		if (p_weight < 1.0f) {
			pose = mesh_poses[i].interpolate_with(pose, p_weight);
		}
		copy_skeleton->set_bone_pose_position(i, pose.origin);
		copy_skeleton->set_bone_pose_rotation(i, pose.basis.get_rotation_quaternion());
	}

	MeshInstance3D *original = Object::cast_to<MeshInstance3D>(ObjectDB::get_instance(mesh_copy.original));
	MeshInstance3D *copy = Object::cast_to<MeshInstance3D>(ObjectDB::get_instance(mesh_copy.mesh));
	if (!original || !copy) {
		return;
	}
	follow_original(original, copy, mesh_copy.instance_parameters);
}
