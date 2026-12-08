specific_ss.add([sdl, files(
	'renderer.c',
	)])
# Its blank picture is a GL texture; a build without OpenGL has none
if opengl.found()
  specific_ss.add(gloffscreen)
endif
