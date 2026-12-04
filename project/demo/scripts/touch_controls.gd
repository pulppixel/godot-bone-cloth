extends Control

const SPRINT_RISE := 150.0

@export var player: Node
@export var prompts: Control

var _finger := -1
var _sprinting := false
var _locked := false

@onready var _stick: VirtualJoystick = $Stick
@onready var _sprint: TextureRect = $Sprint
@onready var _aim: TouchScreenButton = $Right/Aim
@onready var _interact: TouchScreenButton = $Right/Interact
@onready var _sprint_normal: Texture2D = _sprint.texture
@onready var _sprint_on: Texture2D = preload("res://demo/ui/touch/button_circle_highlight.png")


func _ready() -> void:
	if not DisplayServer.is_touchscreen_available():
		queue_free()
		return
	prompts.hide()
	_sprint.hide()
	_stick.pressed.connect(_unlock)
	_stick.released.connect(_on_stick_released)
	_aim.pressed.connect(_toggle_aim)


func _process(_delta: float) -> void:
	_interact.visible = player.pick_prompt.visible


func _input(event: InputEvent) -> void:
	var touch := event as InputEventScreenTouch
	if touch and touch.pressed and _finger < 0 and _stick.get_global_rect().has_point(touch.position):
		_finger = touch.index
		_sprint.position = touch.position + Vector2(0.0, -SPRINT_RISE) - _sprint.size * 0.5
		_sprint.show()
	elif touch and not touch.pressed and touch.index == _finger:
		_finger = -1
	var drag := event as InputEventScreenDrag
	if drag and drag.index == _finger:
		_set_sprinting(_sprint.get_global_rect().has_point(drag.position))


func _on_stick_released(_input_vector: Vector2) -> void:
	if not _sprinting:
		_sprint.hide()
		return
	_locked = true
	Input.action_press.call_deferred("move_forward")


func _unlock() -> void:
	if not _locked:
		return
	_locked = false
	Input.action_release("move_forward")
	_set_sprinting(false)


func _set_sprinting(on: bool) -> void:
	if on == _sprinting:
		return
	_sprinting = on
	_sprint.texture = _sprint_on if on else _sprint_normal
	if on:
		Input.action_press("run")
	else:
		Input.action_release("run")


func _toggle_aim() -> void:
	if Input.is_action_pressed("aim"):
		Input.action_release("aim")
	else:
		Input.action_press("aim")
