#include "bone_cloth_simulator_3d.h"
#include "bone_cloth_wind_3d.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/viewport.hpp>

using namespace godot;

static constexpr float LINK_COMPLIANCE = 1e-9f;
static constexpr float LINK_SPACING_RAMP = 0.3f;

static constexpr float WIND_BASE_SPEED = 7.5f;
static constexpr float WIND_NOISE_RATE = 2.3132f;
static constexpr float WIND_NOISE_BLEND = 0.7f;
static constexpr float WIND_TURN = Math::deg_to_rad(45.0f);
static constexpr double WIND_ROOT_SPREAD = 0.24;
static constexpr double WIND_TIP_DELAY = Math::deg_to_rad(120.0);
static constexpr float WIND_YAW_SHARE = 0.38f;
static constexpr double WIND_SWELL_SECONDS = 8.0;
static constexpr float WIND_SWELL_MIN = 0.6f;
static constexpr float WIND_CONTACT_DECAY = 0.6f;

static constexpr float MOVEMENT_LIMIT_CARRY = 0.95f;
static constexpr float CENTRIFUGAL_RATE = 1.8f;

static constexpr double ROOT_SPRING_NOISE_SPREAD = 49.6198;
static constexpr double ROOT_SPRING_NOISE_RATE = 2.4512;
static constexpr float ROOT_SPRING_NOISE_SCALE = 0.6f;

static constexpr float TETHER_RAMP = 0.3f;
static constexpr float TETHER_VELOCITY_DAMPING = 0.7f;
static constexpr float STATIC_FRICTION_GAIN = 0.04f;
static constexpr float STATIC_FRICTION_RELEASE = 0.05f;
static constexpr float STATIC_FRICTION_SLIP_SPEED = 0.2f;

void BoneClothSimulator3D::_read_pose(Skeleton3D *p_skeleton, Chain &p_chain) {
	for (Joint &joint : p_chain.joints) {
		if (joint.bone >= 0) {
			const Transform3D pose = p_skeleton->get_bone_global_pose(joint.bone);
			joint.current_pose_location = pose.origin;
			joint.animated_location = pose.origin;
			joint.pose_basis = pose.basis;
			joint.animated_basis = pose.basis;
		}
	}

	Joint &tip = p_chain.joints[p_chain.joints.size() - 1];
	if (tip.bone < 0) {
		const Joint &end = p_chain.joints[p_chain.joints.size() - 2];
		tip.current_pose_location = end.current_pose_location + end.pose_basis.orthonormalized().xform(p_chain.end_axis) * (p_chain.end_bone_length * units_per_meter);
		tip.animated_location = tip.current_pose_location;
	}
}

// inspector에서 새로 만든 Curve는 점이 없어서 0을 돌려주므로, 곱하지 않고 1을 쓴다.
static float sample_curve(const Ref<Curve> &p_curve, float p_rate) {
	return p_curve.is_valid() && p_curve->get_point_count() > 0 ? p_curve->sample_baked(p_rate) : 1.0f;
}

static float per_step(float p_rate, float p_scale) {
	return p_scale == 1.0f ? p_rate : 1.0f - Math::pow(1.0f - CLAMP(p_rate, 0.0f, 1.0f), p_scale);
}

static float spring_per_step(float p_stiffness, float p_scale) {
	return p_scale == 1.0f ? p_stiffness : MIN(2.0f - 2.0f * Math::cos(Math::acos(1.0f - 0.5f * p_stiffness) * p_scale), 1.0f);
}

void BoneClothSimulator3D::_update_joint_settings(Chain &p_chain) {
	for (Joint &joint : p_chain.joints) {
		joint.drag = per_step(CLAMP(drag * sample_curve(drag_damping_curve, joint.length_rate), 0.0f, 1.0f), step_scale);
		joint.stiffness = CLAMP(stiffness * sample_curve(stiffness_damping_curve, joint.length_rate), 0.0f, 1.0f);
		joint.stiffness_damping = stiffness_velocity_damping;
		if (step_scale != 1.0f) {
			const float relax = per_step(joint.stiffness * stiffness_velocity_damping, step_scale);
			joint.stiffness = MIN(relax + spring_per_step(joint.stiffness * (1.0f - stiffness_velocity_damping), step_scale), 1.0f);
			joint.stiffness_damping = joint.stiffness > 0.0f ? relax / joint.stiffness : 0.0f;
		}
		joint.radius = MAX(radius * sample_curve(radius_damping_curve, joint.length_rate), 0.0f) * units_per_meter;
		joint.limit_angle = MAX(limit_angle * sample_curve(limit_angle_damping_curve, joint.length_rate), 0.0f);
		if (limit_angle_mode == LIMIT_ANGLE_MODE_PER_AXIS) {
			joint.swing_limit = make_swing_limit(joint.twist_axis, limit_angle_lower, limit_angle_upper, sample_curve(limit_angle_damping_curve, joint.length_rate));
		}
		joint.gravity = gravity * sample_curve(gravity_damping_curve, joint.length_rate) * units_per_meter;
		joint.wind = wind_influence * sample_curve(wind_influence_damping_curve, joint.length_rate) * units_per_meter;
		joint.spacing = per_step(CLAMP(link_spacing * sample_curve(link_spacing_damping_curve, joint.length_rate), 0.0f, 1.0f), step_scale);
		joint.max_distance = MAX(max_distance * sample_curve(max_distance_damping_curve, joint.length_rate), 0.0f) * units_per_meter;
		joint.backstop_distance = MAX(backstop_distance * sample_curve(backstop_damping_curve, joint.length_rate), 0.0f) * units_per_meter;
	}
}

void BoneClothSimulator3D::_read_center(Skeleton3D *p_skeleton) {
	LocalVector<Chain> &chains = _get_chains();
	Vector3 location_sum;
	Quaternion rotation_sum(0, 0, 0, 0);
	Quaternion first_rotation;
	int count = 0;
	for (const Chain &chain : chains) {
		if (chain.joints.is_empty() || chain.parent_chain >= 0) {
			continue;
		}

		const Joint &root = chain.joints[0];
		const Basis rest = mesh_instance.is_empty() ? p_skeleton->get_bone_global_rest(root.bone).basis.orthonormalized().inverse() : Basis();
		Quaternion rotation = (root.pose_basis.orthonormalized() * rest).get_rotation_quaternion();
		if (count == 0) {
			first_rotation = rotation;
		} else if (first_rotation.dot(rotation) < 0.0f) {
			rotation = -rotation;
		}
		location_sum += root.current_pose_location;
		rotation_sum += rotation;
		count++;
	}

	if (count > 0) {
		frame_center = location_sum / float(count);
		frame_center_rotation = rotation_sum.normalized();
	}
}

void BoneClothSimulator3D::_read_backstop_center(Skeleton3D *p_skeleton) {
	if (backstop_bone < 0) {
		return;
	}

	const Transform3D pose = p_skeleton->get_bone_global_pose(backstop_bone);
	backstop_center = pose.origin + pose.basis.get_rotation_quaternion().xform(backstop_position_offset * units_per_meter);
}

void BoneClothSimulator3D::_update_local_shares(StepMotion &r_step, const Vector3 &p_center, const Quaternion &p_center_rotation) const {
	if (local_movement_speed_limit > 0.0f) {
		const float speed = (p_center - (r_step.turn.xform(step_center) + r_step.move)).length() / float(step_seconds) / units_per_meter;
		if (speed > local_movement_speed_limit) {
			r_step.move_share = 1.0f - local_movement_speed_limit / speed;
		}
	}

	if (local_rotation_speed_limit > 0.0f) {
		const float turn_speed = (r_step.turn * step_center_rotation).normalized().angle_to(p_center_rotation) / float(step_seconds);
		if (turn_speed > local_rotation_speed_limit) {
			r_step.turn_share = 1.0f - local_rotation_speed_limit / turn_speed;
		}
	}
}

static float filter_sync_direction(float p_value, BoneClothSimulator3D::SyncDirection p_direction) {
	switch (p_direction) {
		case BoneClothSimulator3D::SYNC_DIRECTION_POSITIVE:
			return MAX(p_value, 0.0f);
		case BoneClothSimulator3D::SYNC_DIRECTION_NEGATIVE:
			return MIN(p_value, 0.0f);
		case BoneClothSimulator3D::SYNC_DIRECTION_NONE:
			return 0.0f;
		default:
			return p_value;
	}
}

Quaternion BoneClothSimulator3D::_get_sync_swing(Skeleton3D *p_skeleton, const SyncBone &p_sync_bone) const {
	const int bone = p_sync_bone.bone;
	const Quaternion rest = p_skeleton->get_bone_rest(bone).basis.get_rotation_quaternion();
	const Quaternion turn = p_skeleton->get_bone_pose_rotation(bone) * rest.inverse();
	const Vector3 axis = rest.xform(Vector3(0, 1, 0));
	const Vector3 along = axis * Vector3(turn.x, turn.y, turn.z).dot(axis);
	Quaternion twist(along.x, along.y, along.z, turn.w);
	twist = twist.length_squared() > 0.0f ? twist.normalized() : Quaternion();
	Quaternion swing = turn * twist.inverse();

	const int parent = p_skeleton->get_bone_parent(bone);
	const SyncDirection *directions = p_sync_bone.directions;
	if (directions[0] != SYNC_DIRECTION_BOTH || directions[1] != SYNC_DIRECTION_BOTH || directions[2] != SYNC_DIRECTION_BOTH) {
		const Quaternion parent_rest = parent >= 0 ? p_skeleton->get_bone_global_rest(parent).basis.get_rotation_quaternion() : Quaternion();
		const Vector3 direction = parent_rest.xform(axis);
		const Vector3 move = parent_rest.xform(swing.xform(axis)) - direction;
		const Vector3 kept = direction + Vector3(filter_sync_direction(move.x, directions[0]), filter_sync_direction(move.y, directions[1]), filter_sync_direction(move.z, directions[2]));
		swing = kept.is_zero_approx() ? Quaternion() : parent_rest.inverse() * Quaternion(direction, kept) * parent_rest;
	}

	const Quaternion parent_rotation = parent >= 0 ? p_skeleton->get_bone_global_pose(parent).basis.get_rotation_quaternion() : Quaternion();
	return parent_rotation * swing * parent_rotation.inverse();
}

float BoneClothSimulator3D::_get_sync_follow(const SyncBone &p_sync_bone, const Vector3 &p_origin, const Vector3 &p_location) const {
	if (p_sync_bone.falloff_outer <= 0.0f) {
		return 1.0f;
	}

	const float distance = p_origin.distance_to(p_location) / units_per_meter;
	const float outer = MAX(p_sync_bone.falloff_outer, p_sync_bone.falloff_inner);
	const float spread = outer - p_sync_bone.falloff_inner;
	const float far = spread > 1e-6f ? CLAMP((distance - p_sync_bone.falloff_inner) / spread, 0.0f, 1.0f) : float(distance >= outer);
	return 1.0f - far * p_sync_bone.falloff_amount;
}

static float get_hang_share(const Vector3 &p_offset, const Vector3 &p_move, const Vector3 &p_normal, float p_spread) {
	if (p_move.is_zero_approx() || p_offset.is_zero_approx()) {
		return 0.0f;
	}

	float share = 0.5f + 0.5f * p_offset.normalized().dot(p_move);
	if (p_spread > 0.0f) {
		share *= CLAMP((p_spread - Math::abs(p_offset.dot(p_normal))) / (p_spread * 0.5f), 0.0f, 1.0f);
	}
	return share;
}

void BoneClothSimulator3D::_apply_sync(Skeleton3D *p_skeleton) {
	LocalVector<Chain> &chains = _get_chains();
	if (sync_bones.is_empty()) {
		return;
	}

	LocalVector<Quaternion> swings;
	LocalVector<Vector3> origins;
	LocalVector<Vector3> moves;
	LocalVector<Vector3> normals;
	for (const SyncBone &sync_bone : sync_bones) {
		Quaternion swing;
		Vector3 origin;
		Vector3 move;
		Vector3 normal;
		if (sync_bone.bone >= 0) {
			swing = _get_sync_swing(p_skeleton, sync_bone);
			origin = p_skeleton->get_bone_global_pose(sync_bone.bone).origin;
			const int parent = p_skeleton->get_bone_parent(sync_bone.bone);
			const Quaternion parent_rotation = parent >= 0 ? p_skeleton->get_bone_global_pose(parent).basis.get_rotation_quaternion() : Quaternion();
			const Vector3 rest_direction = parent_rotation.xform(p_skeleton->get_bone_rest(sync_bone.bone).basis.get_rotation_quaternion().xform(Vector3(0, 1, 0)));
			normal = rest_direction.cross(swing.xform(rest_direction));
			if (normal.is_zero_approx()) {
				normal = Vector3();
			} else {
				normal.normalize();
				move = normal.cross(rest_direction).normalized();
			}
		}
		swings.push_back(swing);
		origins.push_back(origin);
		moves.push_back(move);
		normals.push_back(normal);
	}

	LocalVector<float> spreads;
	for (uint32_t s = 0; s < sync_bones.size(); s++) {
		float spread = 0.0f;
		for (uint32_t other = 0; other < sync_bones.size(); other++) {
			if (other != s && sync_bones[other].bone >= 0 && sync_bones[other].bone != sync_bones[s].bone) {
				const float distance = origins[s].distance_to(origins[other]);
				spread = spread > 0.0f ? MIN(spread, distance) : distance;
			}
		}
		spreads.push_back(spread);
	}

	LocalVector<uint32_t> roots;
	LocalVector<LocalVector<float>> shares;
	roots.resize(chains.size());
	shares.resize(chains.size());
	for (uint32_t c = 0; c < chains.size(); c++) {
		Chain &chain = chains[c];
		roots[c] = chain.parent_chain >= 0 ? roots[chain.parent_chain] : c;
		if (chain.joints.is_empty()) {
			continue;
		}

		const Chain &root_chain = chains[roots[c]];
		Vector3 start;
		if (chain.parent_chain >= 0) {
			start = chains[chain.parent_chain].joints[chain.parent_joint].current_pose_location;
		} else {
			const Vector3 root = chain.joints[0].current_pose_location;
			start = root;
			shares[c].resize(chain.sync_inherited.size());
			for (uint32_t s = 0; s < chain.sync_inherited.size(); s++) {
				shares[c][s] = chain.sync_inherited[s] ? 0.0f : get_hang_share(root - origins[s], moves[s], normals[s], spreads[s]);
				const float hang = shares[c][s] * _get_sync_follow(sync_bones[s], origins[s], root);
				start = origins[s] + Quaternion().slerp(swings[s], hang).xform(start - origins[s]);
			}
		}

		Vector3 last_pose;
		Quaternion last_turn;
		for (uint32_t j = 0; j < chain.joints.size(); j++) {
			Joint &joint = chain.joints[j];
			const Vector3 pose = joint.current_pose_location;
			Quaternion turn;
			for (uint32_t s = 0; s < root_chain.sync_inherited.size(); s++) {
				const float follow = sync * _get_sync_follow(sync_bones[s], origins[s], pose);
				turn = turn * (root_chain.sync_inherited[s] ? Quaternion().slerp(swings[s].inverse(), 1.0f - follow) : Quaternion().slerp(swings[s], follow * shares[roots[c]][s]));
			}
			joint.current_pose_location = j == 0 ? start : chain.joints[j - 1].current_pose_location + last_turn.xform(pose - last_pose);
			joint.pose_basis = Basis(turn) * joint.pose_basis;
			last_pose = pose;
			last_turn = turn;
		}
	}
}

void BoneClothSimulator3D::_propagate_shock() {
	LocalVector<Chain> &chains = _get_chains();
	LocalVector<Transform3D> moves;
	LocalVector<float> shares;
	moves.resize(chains.size());
	shares.resize(chains.size());
	const float step_squared = float(step_seconds * step_seconds);
	for (uint32_t c = 0; c < chains.size(); c++) {
		Chain &chain = chains[c];
		shares[c] = 0.0f;
		if (chain.parent_chain >= 0) {
			moves[c] = moves[chain.parent_chain];
			shares[c] = shares[chain.parent_chain];
		} else if (chain.joints.size() > 1) {
			const Vector3 root = chain.joints[0].pose_location;
			const Vector3 next = chain.joints[1].pose_location;
			const Vector3 last_segment = chain.shock_next - chain.shock_root;
			const Vector3 segment = next - root;
			const Quaternion turn = last_segment.is_zero_approx() || segment.is_zero_approx() ? Quaternion() : Quaternion(last_segment, segment);
			moves[c] = Transform3D(Basis(turn), root - turn.xform(chain.shock_root));
			shares[c] = shock_propagation;
			if (shock_threshold > 0.0f && (next - chain.shock_next * 2.0f + chain.shock_next_before).length() / step_squared / units_per_meter > shock_threshold) {
				shares[c] = 1.0f;
			}
			chain.shock_next_before = chain.shock_next;
			chain.shock_root = root;
			chain.shock_next = next;
		}

		if (shares[c] <= 0.0f || chain.same_as >= 0) {
			continue;
		}

		for (uint32_t i = 1; i < chain.joints.size(); i++) {
			Joint &joint = chain.joints[i];
			joint.location = joint.location.lerp(moves[c].xform(joint.location), shares[c]);
			joint.prev_location = joint.prev_location.lerp(moves[c].xform(joint.prev_location), shares[c]);
		}
	}
}

void BoneClothSimulator3D::_step(const StepMotion &p_step, const LocalVector<PosedCollision> &p_collisions) {
	LocalVector<Chain> &chains = _get_chains();
	for (uint32_t c = 0; c < chains.size(); c++) {
		Chain &chain = chains[c];
		if (!chain.joints.is_empty() && chain.parent_chain < 0 && chain.same_as < 0) {
			Joint &root = chain.joints[0];
			if (root_spring_stiffness > 0.0f) {
				_move_root(chain, c, p_step);
				continue;
			}

			root.prev_location = root.location;
			root.location = root.pose_location;
		}
	}

	for (Chain &chain : chains) {
		if (chain.same_as >= 0) {
			continue;
		}
		_follow_parent_chain(chain);
		_simulate(chain, p_step);
		_tether(chain);
	}

	_solve_links();
	_bend();
	_collide(p_collisions, &Joint::location);
	_solve_links();

	for (Chain &chain : chains) {
		if (chain.same_as >= 0) {
			continue;
		}
		_follow_parent_chain(chain);
		_restore_limits_and_lengths(chain);
	}

	_collide(p_collisions, &Joint::location);
	_solve_links();

	for (Chain &chain : chains) {
		if (chain.same_as >= 0) {
			continue;
		}
		_follow_parent_chain(chain);
		_restore_lengths(chain, &Joint::location, &Joint::pose_location);
		_limit_movement(chain, &Joint::location, &Joint::pose_location, p_step.backstop_center);
	}

	_limit_link_stretch();
	_apply_friction();
}

void BoneClothSimulator3D::_restore_lengths(Chain &p_chain, Vector3 Joint::*p_field, Vector3 Joint::*p_pose_field) {
	for (uint32_t i = 1; i < p_chain.joints.size(); i++) {
		Joint &joint = p_chain.joints[i];
		const Joint &parent = p_chain.joints[i - 1];
		const Vector3 pose_vector = joint.*p_pose_field - parent.*p_pose_field;
		const Vector3 offset = joint.*p_field - parent.*p_field;
		joint.*p_field = parent.*p_field + (offset.is_zero_approx() ? pose_vector : offset.normalized() * pose_vector.length());
	}
}

static Vector3 closest_on_spheres(const Vector3 &p_point, const Vector3 &p_parent, float p_length, const Vector3 &p_center, float p_radius) {
	const Vector3 between = p_center - p_parent;
	const float distance = between.length();
	if (distance < CMP_EPSILON) {
		return p_point;
	}

	const Vector3 axis = between / distance;
	const float along = CLAMP((p_length * p_length - p_radius * p_radius + distance * distance) / (2.0f * distance), -p_length, p_length);
	const float ring = Math::sqrt(MAX(p_length * p_length - along * along, 0.0f));
	const Vector3 ring_center = p_parent + axis * along;
	Vector3 side = p_point - ring_center;
	side -= axis * side.dot(axis);
	if (side.is_zero_approx()) {
		side = axis.get_any_perpendicular();
	}
	return ring_center + side.normalized() * ring;
}

void BoneClothSimulator3D::_limit_movement(Chain &p_chain, Vector3 Joint::*p_field, Vector3 Joint::*p_pose_field, const Vector3 &p_backstop_center) {
	const bool backstop = backstop_bone >= 0 && backstop_radius > 0.0f;
	if (max_distance <= 0.0f && !backstop) {
		return;
	}

	const float sphere_radius = backstop_radius * units_per_meter;
	const float ease = p_field == &Joint::location ? per_step(movement_limit_stiffness, step_scale) : movement_limit_stiffness;
	for (uint32_t i = 1; i < p_chain.joints.size(); i++) {
		Joint &joint = p_chain.joints[i];
		const Joint &parent = p_chain.joints[i - 1];
		const Vector3 pose = joint.*p_pose_field;
		const Vector3 pose_vector = pose - parent.*p_pose_field;
		const float length = pose_vector.length();
		const Vector3 start = joint.*p_field;
		const Vector3 offset = start - parent.*p_field;
		const Vector3 reached = parent.*p_field + (offset.is_zero_approx() ? pose_vector : offset.normalized() * length);

		Vector3 location = reached;
		if (max_distance > 0.0f && location.distance_to(pose) > joint.max_distance) {
			location = closest_on_spheres(location, parent.*p_field, length, pose, joint.max_distance);
		}

		const Vector3 outward = pose - p_backstop_center;
		if (backstop && !outward.is_zero_approx()) {
			const Vector3 sphere_center = pose - outward.normalized() * (joint.backstop_distance + sphere_radius);
			if (location.distance_to(sphere_center) < sphere_radius) {
				location = closest_on_spheres(location, parent.*p_field, length, sphere_center, sphere_radius);
			}
		}

		const Vector3 eased = reached.lerp(location, ease) - parent.*p_field;
		location = parent.*p_field + (eased.is_zero_approx() ? pose_vector : eased.normalized() * length);
		joint.*p_field = location;
		if (p_field == &Joint::location) {
			joint.prev_location += (location - start) * MOVEMENT_LIMIT_CARRY;
		}
	}
}

void BoneClothSimulator3D::_follow_parent_chain(Chain &p_chain) {
	LocalVector<Chain> &chains = _get_chains();
	if (p_chain.parent_chain >= 0) {
		p_chain.joints[0].location = chains[p_chain.parent_chain].joints[p_chain.parent_joint].location;
	}
}

void BoneClothSimulator3D::_tether(Chain &p_chain) {
	LocalVector<Chain> &chains = _get_chains();
	if (tether_limit <= 0.0f || p_chain.joints.is_empty()) {
		return;
	}

	const Chain *top = &p_chain;
	while (top->parent_chain >= 0) {
		top = &chains[top->parent_chain];
	}
	const Joint &root = top->joints[0];
	for (uint32_t i = 1; i < p_chain.joints.size(); i++) {
		Joint &joint = p_chain.joints[i];
		const Vector3 offset = joint.location - root.location;
		const float distance = offset.length();
		const float pose_distance = joint.pose_location.distance_to(root.pose_location);
		if (distance < 1e-6f || pose_distance < 1e-6f) {
			continue;
		}

		const float ratio = distance / pose_distance;
		if (ratio >= tether_limit) {
			continue;
		}

		const float share = MIN((tether_limit - ratio) / TETHER_RAMP, 1.0f);
		const Vector3 push = offset / distance * ((tether_limit * pose_distance - distance) * share);
		joint.location += push;
		joint.prev_location += push * TETHER_VELOCITY_DAMPING;
	}
}

void BoneClothSimulator3D::_apply_friction() {
	LocalVector<Chain> &chains = _get_chains();
	if (collision_friction <= 0.0f) {
		return;
	}

	const float dt = float(step_seconds);
	const float gain = STATIC_FRICTION_GAIN * step_scale;
	const float release = STATIC_FRICTION_RELEASE * step_scale;
	const float hold_speed = collision_friction * units_per_meter;
	const float slip_speed = STATIC_FRICTION_SLIP_SPEED * units_per_meter;
	for (Chain &chain : chains) {
		if (chain.same_as >= 0) {
			continue;
		}

		for (uint32_t i = 1; i < chain.joints.size(); i++) {
			Joint &joint = chain.joints[i];
			if (joint.contact < 1.0f) {
				joint.static_friction = MAX(joint.static_friction - release, 0.0f);
				continue;
			}

			const Vector3 normal = joint.contact_normal;
			const Vector3 move = joint.location - joint.prev_location;
			const Vector3 slide = move - normal * move.dot(normal);
			const float slide_speed = slide.length() / dt;
			if (slide_speed < hold_speed) {
				joint.static_friction = MIN(joint.static_friction + gain, 1.0f);
			} else {
				joint.static_friction = MAX(joint.static_friction - MAX((slide_speed - hold_speed) / slip_speed * step_scale, release), 0.0f);
			}
			joint.location -= slide * joint.static_friction;
			joint.prev_location -= slide * joint.static_friction;

			const Vector3 velocity = joint.location - joint.prev_location;
			if (!velocity.is_zero_approx()) {
				const float away = 0.5f + 0.5f * normal.dot(velocity.normalized());
				const float against = 1.0f - away * away;
				joint.prev_location = joint.location - velocity * (1.0f - per_step(against * collision_friction, step_scale));
			}
		}
	}
}

Vector3 BoneClothSimulator3D::_get_centrifugal_push(const Joint &p_joint, const StepMotion &p_step, const Vector3 &p_velocity) const {
	const float spin_speed = p_step.spin.length();
	if (centrifugal_acceleration <= 0.0f || spin_speed < 1e-6f || p_velocity.is_zero_approx()) {
		return Vector3();
	}

	const Vector3 axis = p_step.spin / spin_speed;
	const Vector3 offset = p_joint.location - step_center - p_step.center_move;
	const Vector3 away = offset - axis * axis.dot(offset);
	const float radius = away.length();
	if (radius < 1e-6f) {
		return Vector3();
	}

	const Vector3 outward = away / radius;
	const float weight = 2.0f - p_joint.length_rate;
	const float taut = CLAMP(p_velocity.normalized().dot(axis.cross(outward)), 0.0f, 1.0f);
	return outward * (weight * spin_speed * spin_speed * radius * taut * centrifugal_acceleration * CENTRIFUGAL_RATE * float(step_seconds));
}

void BoneClothSimulator3D::_move_joint(Joint &r_joint, const StepMotion &p_step, const Vector3 &p_force) {
	const float dt = float(step_seconds);

	const float depth_share = depth_inertia * (1.0f - r_joint.length_rate * r_joint.length_rate);
	const float share = p_step.move_share + (1.0f - p_step.move_share) * depth_share;
	const float turn_share = p_step.turn_share + (1.0f - p_step.turn_share) * depth_share;
	if (share > 0.0f || turn_share > 0.0f) {
		const Vector3 move = p_step.center_move * share;
		const Quaternion turn = Quaternion().slerp(p_step.center_turn, turn_share);
		r_joint.location = step_center + turn.xform(r_joint.location - step_center) + move;
		r_joint.prev_location = step_center + turn.xform(r_joint.prev_location - step_center) + move;
	}

	Vector3 velocity = (r_joint.location - r_joint.prev_location) / dt;

	const Vector3 carried = (prev_step_move + prev_step_turn.xform(r_joint.prev_location) - r_joint.prev_location) / dt * (1.0f - share);
	if (joint_speed_limit > 0.0f) {
		velocity = (velocity - carried).limit_length(joint_speed_limit * units_per_meter) + carried;
	}
	velocity += _get_centrifugal_push(r_joint, p_step, velocity - carried);

	r_joint.prev_location = r_joint.location;
	velocity *= (1.0f - r_joint.drag) * p_step.velocity_share;
	velocity += p_force * dt;

	r_joint.location += velocity * dt;
	r_joint.location += (p_step.move - prev_step_move) * (1.0f - share);
	r_joint.location += (p_step.turn.xform(r_joint.prev_location) - prev_step_turn.xform(r_joint.prev_location)) * (1.0f - turn_share);
}

void BoneClothSimulator3D::_move_root(Chain &r_chain, uint32_t p_index, const StepMotion &p_step) {
	Joint &root = r_chain.joints[0];
	_move_joint(root, p_step, Vector3());

	float stiffness = root_spring_stiffness;
	if (root_spring_noise > 0.0f) {
		const Vector3 at = root.location / units_per_meter;
		const double time = (wind_seconds + p_index * ROOT_SPRING_NOISE_SPREAD) * ROOT_SPRING_NOISE_RATE + (at.x + at.y + at.z);
		stiffness = CLAMP(stiffness + stiffness * float(Math::sin(time)) * root_spring_noise * ROOT_SPRING_NOISE_SCALE, 0.0f, 1.0f);
	}

	const float limit = root_spring_limit * units_per_meter;
	Vector3 offset = ((root.location - root.pose_location) * (1.0f - spring_per_step(stiffness, step_scale))).limit_length(limit);

	if (r_chain.joints.size() > 1) {
		const Vector3 forward = (r_chain.joints[1].pose_location - root.pose_location).normalized();
		const float along = offset.dot(forward);
		const float side = limit > 0.0f ? MIN((offset - forward * along).length() / limit, 1.0f) : 0.0f;
		const float forward_limit = root_spring_forward_limit * units_per_meter * Math::sqrt(1.0f - side * side);
		if (along > forward_limit) {
			offset -= forward * (along - forward_limit);
		}
	}
	root.location = root.pose_location + offset;
}

void BoneClothSimulator3D::_simulate(Chain &p_chain, const StepMotion &p_step) {
	const float contact_decay = step_scale == 1.0f ? WIND_CONTACT_DECAY : Math::pow(WIND_CONTACT_DECAY, step_scale);
	for (uint32_t i = 1; i < p_chain.joints.size(); i++) {
		Joint &joint = p_chain.joints[i];
		const Joint &parent = p_chain.joints[i - 1];
		_move_joint(joint, p_step, p_step.forces.gravity_direction * (joint.gravity * p_step.forces.gravity_share) + _get_wind_force(joint, p_chain, p_step) * joint.wind);
		joint.contact *= contact_decay;
		const Vector3 target = parent.location + (joint.pose_location - parent.pose_location);
		const Vector3 restore = (target - joint.location) * joint.stiffness;
		joint.location += restore;
		joint.prev_location += restore * joint.stiffness_damping;
	}
}

static double wind_noise(double p_u, double p_seed) {
	const double cell = Math::floor(p_u);
	const double t = p_u - cell;
	const double smooth = t * t * (3.0 - 2.0 * t);
	const double a = Math::fposmod(Math::sin((cell + p_seed) * 12.9898) * 43758.5453, 1.0);
	const double b = Math::fposmod(Math::sin((cell + 1.0 + p_seed) * 12.9898) * 43758.5453, 1.0);
	return Math::lerp(a, b, smooth) * 2.0 - 1.0;
}

Vector3 BoneClothSimulator3D::_get_wind_force(const Joint &p_joint, const Chain &p_chain, const StepMotion &p_step) const {
	const Forces &forces = p_step.forces;
	if (p_joint.wind == 0.0f || forces.wind_speed < 0.01f) {
		return Vector3();
	}

	const double phase = wind_seed + double(p_chain.wind_index) * WIND_ROOT_SPREAD * (1.0 - wind_sync);
	const double sine = Math::sin(phase + wind_time * 10.0 - p_joint.length_rate * WIND_TIP_DELAY);
	const double noise = wind_noise(phase + wind_time * WIND_NOISE_RATE, 1.7);
	const float wave = float(Math::lerp(sine, noise, double(WIND_NOISE_BLEND)));

	const float turbulence = forces.wind_turbulence * wind_turbulence;
	const float pitch = wave * WIND_TURN * turbulence;
	const float yaw = wave * WIND_TURN * WIND_YAW_SHARE * turbulence;
	const Vector3 direction = forces.wind_forward * (Math::cos(pitch) * Math::cos(yaw)) + forces.wind_up * Math::sin(pitch) + forces.wind_side * (Math::cos(pitch) * Math::sin(yaw));

	const float lull = MIN((wave + 1.0f) * 0.5f * CLAMP(1.0f - forces.wind_speed / WIND_BASE_SPEED, 0.0f, 1.0f) * turbulence, 1.0f);
	Vector3 force = direction * (forces.wind_speed * (1.0f - lull) * p_step.wind_swell);
	const float into = force.dot(p_joint.contact_normal);
	if (into < 0.0f) {
		force -= p_joint.contact_normal * (into * p_joint.contact);
	}
	return force;
}

void BoneClothSimulator3D::_solve_links() {
	_space_links();
	_limit_link_stretch();
	if (link_stiffness <= 0.0f) {
		return;
	}

	const float compliance = LINK_COMPLIANCE / float(step_seconds * step_seconds);
	const float stiffness_per_step = per_step(link_stiffness, step_scale);

	for (const Link &link : links) {
		Joint &joint_a = _get_joint(link.a);
		Joint &joint_b = _get_joint(link.b);
		const Vector3 delta = joint_b.location - joint_a.location;
		const float distance = delta.length();
		if (distance <= 0.0f) {
			continue;
		}

		const float delta_lambda = (distance - link.length) / (2.0f + compliance) * stiffness_per_step;
		const Vector3 correction = delta / distance * delta_lambda;
		joint_a.location += correction;
		joint_b.location -= correction;
	}
}

float BoneClothSimulator3D::get_bend_angle(const Vector3 *p_points) {
	const Vector3 n1 = (p_points[2] - p_points[0]).cross(p_points[3] - p_points[0]).normalized();
	const Vector3 n2 = (p_points[3] - p_points[1]).cross(p_points[2] - p_points[1]).normalized();
	const float angle = Math::acos(n1.dot(n2));
	return n1.cross(n2).dot(p_points[3] - p_points[2]) < 0.0f ? -angle : angle;
}

float BoneClothSimulator3D::get_bend_volume(const Vector3 *p_points) {
	return (p_points[1] - p_points[0]).cross(p_points[2] - p_points[0]).dot(p_points[3] - p_points[0]) / 6.0f * BEND_VOLUME_SCALE;
}

void BoneClothSimulator3D::_bend() {
	LocalVector<Chain> &chains = _get_chains();
	if (link_bending <= 0.0f || bends.is_empty()) {
		return;
	}

	const float stiffness = per_step(link_bending, step_scale);
	for (uint32_t i = 0; i < bend_joints.size(); i++) {
		bend_sums[i] = Vector3();
		bend_counts[i] = 0;
	}

	for (const Bend &bend : bends) {
		Vector3 p[4];
		Vector3 pose[4];
		float w[4];
		for (int v = 0; v < 4; v++) {
			const JointRef &ref = bend_joints[bend.joints[v]];
			const Joint &joint = chains[ref.chain].joints[ref.depth];
			p[v] = joint.location;
			pose[v] = joint.pose_location;
			w[v] = ref.depth > 0 ? 1.0f : 0.0f;
		}

		Vector3 corrections[4];
		if (bend.volume) {
			const float rest = get_bend_volume(pose);
			const float volume = get_bend_volume(p);
			const Vector3 gradients[4] = { (p[1] - p[2]).cross(p[3] - p[2]), (p[2] - p[0]).cross(p[3] - p[0]), (p[0] - p[1]).cross(p[3] - p[1]), (p[1] - p[0]).cross(p[2] - p[0]) };
			float lambda = 0.0f;
			for (int v = 0; v < 4; v++) {
				lambda += w[v] * gradients[v].length_squared();
			}
			lambda *= BEND_VOLUME_SCALE;
			if (lambda < 1e-6f) {
				continue;
			}

			lambda = stiffness * (rest - volume) / lambda;
			for (int v = 0; v < 4; v++) {
				corrections[v] = gradients[v] * (lambda * w[v]);
			}
		} else {
			const Vector3 edge = p[3] - p[2];
			const float edge_length = edge.length();
			if (edge_length < 1e-8f) {
				continue;
			}

			Vector3 n1 = (p[2] - p[0]).cross(p[3] - p[0]);
			Vector3 n2 = (p[3] - p[1]).cross(p[2] - p[1]);
			const float n1_squared = n1.length_squared();
			const float n2_squared = n2.length_squared();
			if (n1_squared == 0.0f || n2_squared == 0.0f) {
				continue;
			}
			n1 /= n1_squared;
			n2 /= n2_squared;

			const Vector3 gradients[4] = {
				n1 * edge_length,
				n2 * edge_length,
				n1 * ((p[0] - p[3]).dot(edge) / edge_length) + n2 * ((p[1] - p[3]).dot(edge) / edge_length),
				n1 * ((p[2] - p[0]).dot(edge) / edge_length) + n2 * ((p[2] - p[1]).dot(edge) / edge_length),
			};
			n1.normalize();
			n2.normalize();
			float angle = Math::acos(n1.dot(n2));
			if (n1.cross(n2).dot(edge) < 0.0f) {
				angle = -angle;
			}

			float lambda = 0.0f;
			for (int v = 0; v < 4; v++) {
				lambda += w[v] * gradients[v].length_squared();
			}
			if (lambda == 0.0f) {
				continue;
			}

			lambda = (get_bend_angle(pose) - angle) / lambda * stiffness;
			for (int v = 0; v < 4; v++) {
				corrections[v] = gradients[v] * (-w[v] * lambda);
			}
		}

		for (int v = 0; v < 4; v++) {
			bend_sums[bend.joints[v]] += corrections[v];
			bend_counts[bend.joints[v]]++;
		}
	}

	for (uint32_t i = 0; i < bend_joints.size(); i++) {
		if (bend_counts[i] > 0 && bend_joints[i].depth > 0) {
			chains[bend_joints[i].chain].joints[bend_joints[i].depth].location += bend_sums[i] / float(bend_counts[i]);
		}
	}
}

static Vector3 combine_pushes(const LocalVector<Vector3> &p_pushes) {
	Vector3 direction_sum;
	int count = 0;
	for (const Vector3 &push : p_pushes) {
		if (!push.is_zero_approx()) {
			direction_sum += push.normalized();
			count++;
		}
	}

	if (count == 0 || direction_sum.is_zero_approx()) {
		return Vector3();
	}

	const float agreement = MIN((direction_sum / float(count)).length(), 1.0f);
	const Vector3 direction = direction_sum.normalized();
	float magnitude = 0.0f;
	for (const Vector3 &push : p_pushes) {
		magnitude = MAX(magnitude, push.dot(direction));
	}

	return direction * magnitude * agreement;
}

static Vector3 slide_on_contact(const LocalVector<Vector3> &p_pushes, const Vector3 &p_move) {
	const Vector3 push = combine_pushes(p_pushes);
	if (push.is_zero_approx()) {
		return p_move;
	}

	const Vector3 normal = push.normalized();
	return p_move - normal * MIN(p_move.dot(normal), 0.0f);
}

void BoneClothSimulator3D::_space_links() {
	if (link_spacing <= 0.0f) {
		return;
	}

	for (const Link &link : links) {
		Joint &joint_a = _get_joint(link.a);
		Joint &joint_b = _get_joint(link.b);
		const float strength = (joint_a.spacing + joint_b.spacing) * 0.5f;
		const float spacing = joint_a.radius + joint_b.radius;
		const Vector3 delta = joint_b.location - joint_a.location;
		const float distance = delta.length();
		if (strength <= 0.0f || distance <= 0.0f || distance >= spacing) {
			continue;
		}

		const float ramp = MIN((1.0f - distance / spacing) / LINK_SPACING_RAMP, 1.0f);
		const Vector3 correction = delta / distance * ((distance - spacing) * ramp * strength * 0.5f);
		joint_a.location += slide_on_contact(joint_a.collision_pushes, correction);
		joint_b.location += slide_on_contact(joint_b.collision_pushes, -correction);
	}
}

void BoneClothSimulator3D::_limit_link_stretch() {
	if (link_stretch_limit <= 0.0f) {
		return;
	}

	const float limit = MAX(link_stretch_limit, 1.0f);
	for (const Link &link : links) {
		if (link.a.depth == 0 && link.b.depth == 0) {
			continue;
		}

		Joint &joint_a = _get_joint(link.a);
		Joint &joint_b = _get_joint(link.b);
		const Vector3 delta = joint_b.location - joint_a.location;
		const float distance = delta.length();
		const float longest = link.length * limit;
		if (distance <= longest) {
			continue;
		}

		const Vector3 correction = delta / distance * ((distance - longest) * 0.5f);
		joint_a.location += slide_on_contact(joint_a.collision_pushes, correction);
		joint_b.location += slide_on_contact(joint_b.collision_pushes, -correction);
	}
}

void BoneClothSimulator3D::_collide_segment(Joint &r_a, Joint &r_b, float p_radius, const LocalVector<PosedCollision> &p_collisions, const LocalVector<bool> &p_collides_a, const LocalVector<bool> &p_collides_b, Vector3 Joint::*p_field, bool p_split) {
	const Vector3 &location_a = r_a.*p_field;
	const Vector3 &location_b = r_b.*p_field;
	for (uint32_t c = 0; c < p_collisions.size(); c++) {
		if (!p_collides_a[c] || !p_collides_b[c]) {
			continue;
		}

		Vector3 a = location_a;
		Vector3 b = location_b;
		p_collisions[c].collision->collide_segment(a, b, p_radius, p_collisions[c].mirror);
		if (a == location_a && b == location_b) {
			continue;
		}

		if (p_split && p_collisions[c].collision->separates(location_a, location_b, p_collisions[c].mirror)) {
			continue;
		}

		const float rest_depth = rest_overlap ? p_collisions[c].collision->get_rest_depth(r_a.rest_location, r_b.rest_location, p_radius, p_collisions[c].mirror) : 0.0f;
		if (rest_depth > 0.0f) {
			a = location_a;
			b = location_b;
			p_collisions[c].collision->collide_segment(a, b, p_radius - rest_depth, p_collisions[c].mirror);
		}

		const Vector3 moved = (a - location_a) + (b - location_b);
		if (moved.is_zero_approx()) {
			continue;
		}

		r_a.collision_pushes.push_back(a - location_a);
		r_b.collision_pushes.push_back(b - location_b);
	}
}

void BoneClothSimulator3D::_collide(const LocalVector<PosedCollision> &p_collisions, Vector3 Joint::*p_field) {
	LocalVector<Chain> &chains = _get_chains();
	for (Chain &chain : chains) {
		for (Joint &joint : chain.joints) {
			joint.collision_pushes.clear();
		}
	}

	for (Chain &chain : chains) {
		if (chain.same_as >= 0) {
			continue;
		}
		for (uint32_t i = 1; i < chain.joints.size(); i++) {
			Joint &parent = chain.joints[i - 1];
			Joint &joint = chain.joints[i];
			_collide_segment(parent, joint, (parent.radius + joint.radius) * 0.5f, p_collisions, chain.collides, chain.collides, p_field, false);
		}
	}

	for (const Link &link : links) {
		Joint &joint_a = _get_joint(link.a);
		Joint &joint_b = _get_joint(link.b);
		_collide_segment(joint_a, joint_b, (joint_a.radius + joint_b.radius) * 0.5f, p_collisions, chains[link.a.chain].collides, chains[link.b.chain].collides, p_field, link_split);
	}

	for (Chain &chain : chains) {
		if (chain.same_as >= 0) {
			continue;
		}

		for (uint32_t i = 1; i < chain.joints.size(); i++) {
			Joint &joint = chain.joints[i];
			const Vector3 push = combine_pushes(joint.collision_pushes);
			if (p_field == &Joint::location && !push.is_zero_approx()) {
				const Vector3 normal = push.normalized();
				joint.contact = 1.0f;
				joint.contact_normal = normal;
				Vector3 velocity = joint.location - joint.prev_location;
				const float into = velocity.dot(normal);
				if (into < 0.0f) {
					velocity -= normal * into;
				}
				joint.location += push;
				joint.prev_location = joint.location - velocity;
			} else {
				joint.*p_field += push;
			}
		}
	}
}

static Vector3 limit_to_cone(const Vector3 &p_offset, const Vector3 &p_pose_vector, float p_limit, float p_stiffness) {
	const Vector3 pose_direction = p_pose_vector.normalized();
	const Vector3 direction = p_offset.normalized();
	const Vector3 axis = pose_direction.cross(direction);
	const float angle = Math::atan2(axis.length(), pose_direction.dot(direction));
	if (angle <= p_limit) {
		return p_offset;
	}

	const Vector3 turn_axis = axis.is_zero_approx() ? pose_direction.get_any_perpendicular() : axis.normalized();
	return p_offset.rotated(turn_axis, (p_limit - angle) * p_stiffness);
}

Vector3 BoneClothSimulator3D::_limit_to_axes(const Vector3 &p_offset, const Vector3 &p_pose_vector, const Joint &p_parent, const Joint &p_joint, float p_stiffness) const {
	const Vector3 pose_direction = p_pose_vector.normalized();
	const Vector3 direction = p_offset.normalized();
	if (pose_direction.is_zero_approx() || direction.is_zero_approx()) {
		return p_offset;
	}

	Vector3 clamped = direction;
	const SwingFrame frame = make_swing_frame(p_parent.pose_basis, p_joint.twist_axis, pose_direction);
	if (!clamp_direction(frame, pose_direction, p_joint.swing_limit, clamped)) {
		return p_offset;
	}
	return (p_stiffness < 1.0f ? direction.slerp(clamped, p_stiffness) : clamped) * p_offset.length();
}

void BoneClothSimulator3D::_restore_limits_and_lengths(Chain &p_chain) {
	const float limit_stiffness = per_step(limit_angle_stiffness, step_scale);
	for (uint32_t i = 1; i < p_chain.joints.size(); i++) {
		Joint &joint = p_chain.joints[i];
		const Joint &parent = p_chain.joints[i - 1];
		const Vector3 pose_vector = joint.pose_location - parent.pose_location;

		Vector3 offset = joint.location - parent.location;
		if (limit_angle_mode == LIMIT_ANGLE_MODE_PER_AXIS) {
			offset = _limit_to_axes(offset, pose_vector, parent, joint, limit_stiffness);
		} else if (limit_angle > 0.0f) {
			offset = limit_to_cone(offset, pose_vector, joint.limit_angle, limit_stiffness);
		}

		joint.location = parent.location + offset.normalized() * pose_vector.length();
	}
}

Vector3 BoneClothSimulator3D::_get_root_display(const Chain &p_chain) const {
	const LocalVector<Chain> &chains = _get_chains();
	const Joint &root = p_chain.joints[0];
	return p_chain.parent_chain >= 0 ? chains[p_chain.parent_chain].joints[p_chain.parent_joint].display_location : root.current_pose_location + (root.location - root.pose_location);
}

void BoneClothSimulator3D::_update_display(Chain &p_chain, float p_follow) {
	p_chain.joints[0].display_location = _get_root_display(p_chain);

	for (uint32_t i = 1; i < p_chain.joints.size(); i++) {
		Joint &joint = p_chain.joints[i];
		const Vector3 next_location = joint.location + (joint.location - joint.prev_location);
		joint.display_location = joint.display_location.lerp(next_location, p_follow);
	}
}

void BoneClothSimulator3D::_write_rotations(Skeleton3D *p_skeleton, const Chain &p_chain, float p_weight) {
	Quaternion turn;
	for (uint32_t i = p_chain.parent_chain >= 0 ? 2 : 1; i < p_chain.joints.size(); i++) {
		const Joint &joint = p_chain.joints[i];
		const Joint &parent = p_chain.joints[i - 1];
		const Vector3 pose_vector = turn.xform(joint.current_pose_location - parent.current_pose_location);
		const Vector3 display_vector = joint.display_location - parent.display_location;
		if (parent.branched) {
			turn = Quaternion();
		} else if (!pose_vector.is_zero_approx() && !display_vector.is_zero_approx()) {
			turn = Quaternion(pose_vector, display_vector) * turn;
		}
		Transform3D pose(Basis(turn) * parent.pose_basis, parent.display_location);
		if (p_weight < 1.0f) {
			pose = Transform3D(parent.animated_basis, parent.animated_location).interpolate_with(pose, p_weight);
		}
		p_skeleton->set_bone_global_pose(parent.bone, pose);
	}
}

void BoneClothSimulator3D::_read_frame(Skeleton3D *p_skeleton) {
	LocalVector<Chain> &chains = _get_chains();
	if (!mesh_instance.is_empty()) {
		_read_mesh_pose(p_skeleton);
	}
	for (Chain &chain : chains) {
		if (!chain.joints.is_empty()) {
			if (mesh_instance.is_empty()) {
				_read_pose(p_skeleton, chain);
			}
			_update_joint_settings(chain);
		}
	}

	_apply_sync(p_skeleton);
	_read_center(p_skeleton);
	_read_backstop_center(p_skeleton);
}

bool BoneClothSimulator3D::_update_culling(Skeleton3D *p_skeleton) {
	distance_weight = 1.0f;
	if (camera_culling == CAMERA_CULLING_OFF && distance_culling <= 0.0f) {
		return true;
	}

	const Viewport *viewport = get_viewport();
	const Camera3D *camera = viewport ? viewport->get_camera_3d() : nullptr;
	if (!camera || Engine::get_singleton()->is_editor_hint()) {
		return true;
	}

	bool far = false;
	if (distance_culling > 0.0f) {
		const float distance = camera->get_global_position().distance_to(p_skeleton->get_global_position());
		const float fade = distance_culling * distance_culling_fade;
		far = distance >= distance_culling;
		if (fade > 0.0f) {
			distance_weight = CLAMP((distance_culling - distance) / fade, 0.0f, 1.0f);
		}
	}

	const bool hidden = camera_culling != CAMERA_CULLING_OFF && !_is_on_screen(p_skeleton, camera);
	if (far || hidden) {
		if (far || camera_culling == CAMERA_CULLING_RESET) {
			needs_reset = true;
		}
		return false;
	}
	return true;
}

bool BoneClothSimulator3D::_is_on_screen(const Skeleton3D *p_skeleton, const Camera3D *p_camera) const {
	const LocalVector<Chain> &chains = _get_chains();
	AABB local_bounds;
	bool found = false;
	float margin = 0.0f;
	for (const Chain &chain : chains) {
		if (chain.joints.is_empty()) {
			continue;
		}
		const Vector3 shift = mesh_instance.is_empty() ? p_skeleton->get_bone_global_pose(chain.joints[0].bone).origin - chain.joints[0].display_location : Vector3();
		for (const Joint &joint : chain.joints) {
			if (found) {
				local_bounds.expand_to(joint.display_location + shift);
			} else {
				local_bounds.position = joint.display_location + shift;
				found = true;
			}
			margin = MAX(margin, joint.radius);
		}
	}

	if (!found) {
		return true;
	}

	const AABB bounds = p_skeleton->get_global_transform().xform(local_bounds.grow(margin));
	const TypedArray<Plane> planes = p_camera->get_frustum();
	for (int i = 0; i < planes.size(); i++) {
		const Plane plane = planes[i];
		const Vector3 nearest = bounds.position + Vector3(plane.normal.x > 0.0f ? 0.0f : bounds.size.x, plane.normal.y > 0.0f ? 0.0f : bounds.size.y, plane.normal.z > 0.0f ? 0.0f : bounds.size.z);
		if (plane.is_point_over(nearest)) {
			return false;
		}
	}
	return true;
}

void BoneClothSimulator3D::_reset(const Transform3D &p_skeleton_transform) {
	LocalVector<Chain> &chains = _get_chains();
	needs_reset = false;
	for (Chain &chain : chains) {
		for (Joint &joint : chain.joints) {
			joint.location = joint.current_pose_location;
			joint.prev_location = joint.current_pose_location;
			joint.pose_location = joint.current_pose_location;
			joint.display_location = joint.current_pose_location;
			joint.static_friction = 0.0f;
			joint.contact = 0.0f;
			joint.collision_pushes.clear();
		}
	}

	reset_to_skeleton = p_skeleton_transform.basis.inverse();
	stabilization = stabilization_time > 0.0f ? 0.0f : 1.0f;
	_reset_motion(p_skeleton_transform);
}

void BoneClothSimulator3D::_reset_motion(const Transform3D &p_skeleton_transform) {
	LocalVector<Chain> &chains = _get_chains();
	for (Chain &chain : chains) {
		for (Joint &joint : chain.joints) {
			joint.prev_pose_location = joint.current_pose_location;
		}
		if (chain.joints.size() > 1) {
			chain.shock_root = chain.joints[0].current_pose_location;
			chain.shock_next = chain.joints[1].current_pose_location;
			chain.shock_next_before = chain.shock_next;
		}
	}

	step_time = 0.0;
	prev_skeleton_transform = p_skeleton_transform;
	has_prev_anchor = false;
	prev_step_move = Vector3();
	prev_step_turn = Quaternion();
	smoothing_velocity = Vector3();
	prev_frame_center = frame_center;
	prev_frame_center_rotation = frame_center_rotation;
	step_center = frame_center;
	step_center_rotation = frame_center_rotation;
	prev_backstop_center = backstop_center;
}

void BoneClothSimulator3D::_gather_collisions(LocalVector<PosedCollision> &r_collisions) const {
	for (int i = 0; i < get_child_count(); i++) {
		BoneClothCollision3D *collision = Object::cast_to<BoneClothCollision3D>(get_child(i));
		if (collision) {
			collision->sync_pose();
			r_collisions.push_back({ collision, false });
		}
	}

	const uint32_t collision_count = r_collisions.size();
	for (uint32_t i = 0; i < collision_count; i++) {
		if (r_collisions[i].collision->has_mirror()) {
			r_collisions.push_back({ r_collisions[i].collision, true });
		}
	}
}

void BoneClothSimulator3D::_follow_anchor() {
	Node3D *node = Object::cast_to<Node3D>(get_node_or_null(anchor));
	if (!node) {
		has_prev_anchor = false;
		return;
	}

	const Transform3D anchor_transform = node->get_global_transform_interpolated();
	if (has_prev_anchor) {
		const Transform3D anchor_move = anchor_transform * prev_anchor_transform.affine_inverse();
		const float share = 1.0f - anchor_inertia;
		prev_skeleton_transform = prev_skeleton_transform.interpolate_with(anchor_move * prev_skeleton_transform, share);
		smoothing_velocity = Quaternion().slerp(anchor_move.basis.get_rotation_quaternion(), share).xform(smoothing_velocity);
	}
	prev_anchor_transform = anchor_transform;
	has_prev_anchor = true;
}

bool BoneClothSimulator3D::_is_teleported(const Transform3D &p_skeleton_transform) const {
	const Transform3D move = p_skeleton_transform.affine_inverse() * prev_skeleton_transform;
	return (teleport_distance > 0.0f && move.origin.length() > teleport_distance * units_per_meter) || (teleport_angle > 0.0f && Quaternion().angle_to(move.basis.get_rotation_quaternion()) > teleport_angle);
}

BoneClothSimulator3D::FrameMotion BoneClothSimulator3D::_measure_motion(double p_delta, const Transform3D &p_skeleton_transform, bool p_teleported) {
	FrameMotion motion;
	motion.skeleton_transform = p_skeleton_transform;

	const Transform3D move = p_skeleton_transform.affine_inverse() * prev_skeleton_transform;

	motion.teleported = p_teleported;

	motion.elapsed = step_time + p_delta;
	const double cap = max_steps_per_frame * step_seconds;
	step_time = MIN(motion.elapsed, cap);
	motion.dropped = motion.elapsed - step_time;
	motion.step_count = motion.elapsed >= cap ? max_steps_per_frame : int(step_time / step_seconds);
	step_time -= motion.step_count * step_seconds;

	const float share = float(step_seconds / motion.elapsed);
	const float speed_limit = movement_speed_limit * units_per_meter;
	motion.step_move = (move.origin * share * inertia).limit_length(speed_limit * float(step_seconds));
	motion.step_turn = Quaternion().slerp(move.basis.get_rotation_quaternion(), share * inertia);
	const float max_turn = rotation_speed_limit * float(step_seconds);
	if (motion.step_turn.get_angle() > max_turn) {
		motion.step_turn = Quaternion(motion.step_turn.get_axis().normalized(), max_turn);
	}

	if (motion.teleported) {
		motion.step_move = prev_step_move;
		motion.step_turn = prev_step_turn;
	}

	motion.smoothing = inertia_smoothing >= 1e-6f && !motion.teleported;
	motion.smoothing_rate = per_step(CLAMP(Math::pow(1.0f - inertia_smoothing, 3.0f) * 0.99f + 0.01f, 0.0f, 1.0f), step_scale);
	motion.frame_velocity = p_skeleton_transform.basis.xform((-move.origin / float(motion.elapsed)).limit_length(speed_limit));
	motion.to_skeleton = p_skeleton_transform.basis.inverse();
	Forces &forces = motion.forces;
	forces.gravity_direction = motion.to_skeleton.xform(gravity_direction).normalized();
	if (gravity_falloff > 0.0f) {
		const Vector3 rest_down = frame_center_rotation.xform(reset_to_skeleton.xform(gravity_direction).normalized());
		const float upright = CLAMP(rest_down.dot(forces.gravity_direction) * 0.5f + 0.5f, 0.0f, 1.0f);
		forces.gravity_share = Math::lerp(1.0f - gravity_falloff, 1.0f, 1.0f - upright);
	}
	const BoneClothWind3D::Total wind = BoneClothWind3D::get_total_wind(this);
	forces.wind_speed = wind.force.length();
	forces.wind_turbulence = wind.turbulence;
	motion.wind_rate = MIN((0.2f + forces.wind_speed / WIND_BASE_SPEED * 0.5f) * wind.frequency * wind_frequency, 1.5f);
	if (forces.wind_speed >= 0.01f) {
		const Vector3 forward = wind.force / forces.wind_speed;
		const Vector3 cross = forward.cross(Vector3(0, 1, 0));
		const Vector3 side = cross.is_zero_approx() ? forward.get_any_perpendicular() : cross.normalized();
		const Vector3 up = side.cross(forward);
		forces.wind_forward = motion.to_skeleton.xform(forward).normalized();
		forces.wind_up = motion.to_skeleton.xform(up).normalized();
		forces.wind_side = motion.to_skeleton.xform(side).normalized();
	}

	return motion;
}

void BoneClothSimulator3D::_run_steps(FrameMotion &r_motion, const LocalVector<PosedCollision> &p_collisions) {
	LocalVector<Chain> &chains = _get_chains();
	const float speed_limit = movement_speed_limit * units_per_meter;
	for (int step = 0; step < r_motion.step_count; step++) {
		if (r_motion.smoothing) {
			smoothing_velocity = smoothing_velocity.lerp(r_motion.frame_velocity, r_motion.smoothing_rate);
			r_motion.step_move = (r_motion.to_skeleton.xform(-smoothing_velocity) * float(step_seconds) * inertia).limit_length(speed_limit * float(step_seconds));
		}

		const float weight = float(step + 1) / float(r_motion.step_count);
		for (Chain &chain : chains) {
			for (Joint &joint : chain.joints) {
				joint.pose_location = joint.prev_pose_location.lerp(joint.current_pose_location, weight);
			}
		}
		_propagate_shock();

		const Vector3 center = prev_frame_center.lerp(frame_center, weight);
		const Quaternion center_rotation = prev_frame_center_rotation.slerp(frame_center_rotation, weight).normalized();
		StepMotion step_motion;
		step_motion.forces = r_motion.forces;
		wind_time += r_motion.wind_rate * step_seconds;
		wind_seconds += step_seconds;
		step_motion.wind_swell = Math::lerp(WIND_SWELL_MIN, 1.0f, float(wind_noise(wind_seconds / WIND_SWELL_SECONDS, wind_swell_seed)) * 0.5f + 0.5f);
		step_motion.move = r_motion.step_move;
		step_motion.turn = r_motion.step_turn;
		step_motion.center_move = center - step_center;
		step_motion.center_turn = (center_rotation * step_center_rotation.inverse()).normalized();
		Quaternion spin = (step_motion.center_turn * r_motion.step_turn.inverse()).normalized();
		if (spin.w < 0.0f) {
			spin = -spin;
		}
		step_motion.spin = Vector3(spin.x, spin.y, spin.z).normalized() * (spin.get_angle() / float(step_seconds));
		step_motion.backstop_center = prev_backstop_center.lerp(backstop_center, weight);

		_update_local_shares(step_motion, center, center_rotation);
		if (stabilization < 1.0f) {
			step_motion.move_share = Math::lerp(step_motion.move_share, 1.0f, 1.0f - stabilization);
			step_motion.turn_share = Math::lerp(step_motion.turn_share, 1.0f, 1.0f - stabilization);
			step_motion.velocity_share = stabilization;
			stabilization = stabilization_time > 0.0f ? MIN(stabilization + float(step_seconds) / stabilization_time, 1.0f) : 1.0f;
		}
		_step(step_motion, p_collisions);

		step_center = center;
		step_center_rotation = center_rotation;

		prev_step_move = r_motion.step_move;
		prev_step_turn = r_motion.step_turn;
	}
}

void BoneClothSimulator3D::_settle_display(double p_delta, const FrameMotion &p_motion, const LocalVector<PosedCollision> &p_collisions) {
	LocalVector<Chain> &chains = _get_chains();
	const double spent = p_motion.teleported ? 1.0 : (p_motion.step_count * step_seconds + p_motion.dropped) / p_motion.elapsed;
	prev_skeleton_transform = prev_skeleton_transform.interpolate_with(p_motion.skeleton_transform, float(spent));

	const float follow = float(p_delta / (step_seconds - step_time + p_delta));
	for (Chain &chain : chains) {
		if (!chain.joints.is_empty() && chain.same_as < 0) {
			_update_display(chain, follow);
		}
	}

	_collide(p_collisions, &Joint::display_location);
	for (Chain &chain : chains) {
		if (!chain.joints.is_empty() && chain.same_as < 0) {
			_restore_lengths(chain, &Joint::display_location, &Joint::current_pose_location);
			_limit_movement(chain, &Joint::display_location, &Joint::current_pose_location, backstop_center);
		}
	}
}

void BoneClothSimulator3D::_copy_same_chains() {
	LocalVector<Chain> &chains = _get_chains();
	for (Chain &chain : chains) {
		if (chain.same_as < 0) {
			continue;
		}

		const Chain &same = chains[chain.same_as];
		for (uint32_t i = 0; i < chain.joints.size(); i++) {
			Joint &joint = chain.joints[i];
			const Joint &from = same.joints[i];
			joint.location = from.location;
			joint.display_location = from.display_location;
		}
	}
}

void BoneClothSimulator3D::_end_frame(Skeleton3D *p_skeleton) {
	LocalVector<Chain> &chains = _get_chains();
	_copy_same_chains();
	prev_frame_center = frame_center;
	prev_frame_center_rotation = frame_center_rotation;
	prev_backstop_center = backstop_center;

	const float weight = stabilization * distance_weight;
	for (Chain &chain : chains) {
		for (Joint &joint : chain.joints) {
			joint.prev_pose_location = joint.current_pose_location;
		}

		if (mesh_instance.is_empty()) {
			_write_rotations(p_skeleton, chain, weight);
		}
	}
	if (!mesh_instance.is_empty()) {
		_write_mesh(weight * get_influence());
	}

	update_gizmos();
}
