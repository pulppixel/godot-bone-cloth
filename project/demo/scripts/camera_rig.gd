extends Node3D

const CharacterSkin := preload("res://demo/scripts/skin.gd")

const TIME_STEP := 0.1
@export var mouse_deg_per_px := 0.15
@export var touch_deg_per_px := 0.3
@export var stick_deg_per_sec := 150.0
@export var pitch_min_deg := -60.0
@export var pitch_max_deg := 30.0
@export var zoom_min := 1.0
@export var zoom_max := 6.0
@export var zoom_step := 0.25
@export var aim_length := 1.2
@export var aim_shoulder := 0.45
@export var kick_deg := 0.3
@export var kick_time := 0.08

var _last_ticks := 0
var _home_length := 0.0
var _length := 0.0
var _aim := 0.0
var _chest := 0.0
var _neck := 0.0
var _kick := 0.0

@onready var _arm: SpringArm3D = $SpringArm3D
@onready var _camera: Camera3D = $SpringArm3D/Camera3D


func _ready() -> void:
	_arm.add_excluded_object((get_parent() as CollisionObject3D).get_rid())
	_last_ticks = Time.get_ticks_usec()
	_home_length = _arm.spring_length
	_length = _home_length


func frame(character: CharacterSkin) -> void:
	var skeleton := character.skeleton
	var to_feet := character.global_transform.affine_inverse() * skeleton.global_transform
	_chest = (to_feet * skeleton.get_bone_global_rest(skeleton.find_bone(&"UpperChest")).origin).y
	_neck = (to_feet * skeleton.get_bone_global_rest(skeleton.find_bone(&"Neck")).origin).y
	_place()


func _unhandled_input(event: InputEvent) -> void:
	if event is InputEventMouse and event.device == InputEvent.DEVICE_ID_EMULATION:
		return
	if event is InputEventScreenDrag:
		_turn(event.relative * touch_deg_per_px)
	elif event is InputEventMouseMotion and Input.mouse_mode == Input.MOUSE_MODE_CAPTURED:
		_turn(event.screen_relative * mouse_deg_per_px)
	elif event is InputEventMouseButton and event.pressed:
		if event.button_index == MOUSE_BUTTON_WHEEL_UP:
			_zoom(-zoom_step)
		elif event.button_index == MOUSE_BUTTON_WHEEL_DOWN:
			_zoom(zoom_step)
		else:
			Input.mouse_mode = Input.MOUSE_MODE_CAPTURED
	elif event.is_action_pressed("ui_cancel"):
		Input.mouse_mode = Input.MOUSE_MODE_VISIBLE
	elif event is InputEventKey and event.pressed and not event.echo:
		if event.physical_keycode == KEY_COMMA:
			_set_time_scale(Engine.time_scale - TIME_STEP)
		elif event.physical_keycode == KEY_PERIOD:
			_set_time_scale(Engine.time_scale + TIME_STEP)


func _process(_delta: float) -> void:
	var now := Time.get_ticks_usec()
	var real_delta := (now - _last_ticks) / 1000000.0
	_last_ticks = now
	
	var look := Input.get_vector("look_left", "look_right", "look_up", "look_down")
	_turn(look * stick_deg_per_sec * real_delta)
	_kick *= exp(-real_delta / kick_time)
	_camera.rotation.x = _kick


func _turn(degrees: Vector2) -> void:
	rotation.y -= deg_to_rad(degrees.x)
	var tilt := _arm.rotation.x - deg_to_rad(degrees.y)
	_arm.rotation.x = clampf(tilt, deg_to_rad(pitch_min_deg), deg_to_rad(pitch_max_deg))


func kick() -> void:
	_kick += deg_to_rad(kick_deg)


func set_aim(amount: float) -> void:
	_aim = amount
	_place()


func pitch() -> float:
	return _arm.rotation.x


func _zoom(step: float) -> void:
	_length = clampf(_length + step, zoom_min, zoom_max)
	_place()


func _place() -> void:
	_arm.spring_length = lerpf(_length, aim_length, _aim)
	var near := clampf(inverse_lerp(_home_length, zoom_min, _arm.spring_length), 0.0, 1.0)
	_arm.position = Vector3(aim_shoulder * _aim, lerpf(_chest, _neck, near), 0.0)


func _set_time_scale(value: float) -> void:
	Engine.time_scale = snappedf(clampf(value, 0.0, 1.0), TIME_STEP)
	print("Time Scale ", Engine.time_scale)
