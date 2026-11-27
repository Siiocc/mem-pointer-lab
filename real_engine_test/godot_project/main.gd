extends Node3D

var player: CharacterBody3D
var cmd_path: String = ""
var last_cmd: String = ""
var hp_array: PackedInt32Array = PackedInt32Array([1000, 2000, 3000])

func _ready() -> void:
	# Build a realistic 3D scene hierarchy: Environment, Light, Camera, Terrain, 40 3D entities, Player
	var env_node := WorldEnvironment.new()
	var env := Environment.new()
	env.background_mode = Environment.BG_COLOR
	env.background_color = Color(0.15, 0.2, 0.28)
	env_node.environment = env
	add_child(env_node)

	var light := DirectionalLight3D.new()
	light.rotation_degrees = Vector3(-45, 30, 0)
	add_child(light)

	var cam := Camera3D.new()
	cam.position = Vector3(0, 12, 22)
	add_child(cam)
	cam.look_at(Vector3.ZERO)

	# Ground plane
	var ground := StaticBody3D.new()
	var ground_mesh := MeshInstance3D.new()
	var box := BoxMesh.new()
	box.size = Vector3(60, 1, 60)
	ground_mesh.mesh = box
	ground.add_child(ground_mesh)
	var ground_col := CollisionShape3D.new()
	var col_shape := BoxShape3D.new()
	col_shape.size = Vector3(60, 1, 60)
	ground_col.shape = col_shape
	ground.add_child(ground_col)
	ground.position = Vector3(0, -0.5, 0)
	add_child(ground)

	# Entity container with 40 3D entities (each with mesh + collision + nested child components)
	var entities := Node3D.new()
	entities.name = "Entities"
	add_child(entities)

	var shared_sphere := SphereMesh.new()
	shared_sphere.radius = 0.6
	shared_sphere.height = 1.2
	var shared_shape := SphereShape3D.new()
	shared_shape.radius = 0.6

	for i in range(40):
		var npc := CharacterBody3D.new()
		npc.name = "NPC_%02d" % i
		npc.position = Vector3((i % 8 - 4) * 3.0, 1.0, (i / 8 - 2) * 3.0)
		var m := MeshInstance3D.new()
		m.mesh = shared_sphere
		npc.add_child(m)
		var c := CollisionShape3D.new()
		c.shape = shared_shape
		npc.add_child(c)
		var comp := Node3D.new()
		comp.name = "Equipment"
		npc.add_child(comp)
		entities.add_child(npc)

	# Player node inside Entities -> PlayerGroup -> Player
	var player_group := Node3D.new()
	player_group.name = "PlayerGroup"
	entities.add_child(player_group)

	player = CharacterBody3D.new()
	player.name = "Player"
	player.position = Vector3(137.25, 2.0, -42.5)
	var p_mesh := MeshInstance3D.new()
	var cap := CapsuleMesh.new()
	p_mesh.mesh = cap
	player.add_child(p_mesh)
	var p_col := CollisionShape3D.new()
	p_col.shape = CapsuleShape3D.new()
	player.add_child(p_col)
	player_group.add_child(player)

	# Command file path from user args: -- --cmd <path>
	var args := OS.get_cmdline_user_args()
	for idx in range(args.size() - 1):
		if args[idx] == "--cmd":
			cmd_path = args[idx + 1]
	if cmd_path == "":
		cmd_path = OS.get_executable_path().get_base_dir() + "/godot_cmd.txt"

	print("GODOT_READY pid=%d x=%.4f" % [OS.get_process_id(), player.position.x])

func _process(_delta: float) -> void:
	if cmd_path != "" and FileAccess.file_exists(cmd_path):
		var f := FileAccess.open(cmd_path, FileAccess.READ)
		if f:
			var content := f.get_as_text().strip_edges()
			f.close()
			if content != "" and content != last_cmd:
				last_cmd = content
				if content == "quit":
					get_tree().quit()
				elif content.begins_with("x="):
					var val := content.substr(2).to_float()
					player.position = Vector3(val, player.position.y, player.position.z)
					print("GODOT_SET x=%.4f" % player.position.x)
