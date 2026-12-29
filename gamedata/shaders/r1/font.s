function normal(shader, t_base, t_second, t_detail)
	shader:begin("null","font")
		:fog(false)
		:zb(false,false)
		:blend(true,blend.srcalpha,blend.invsrcalpha)
		:aref(true,32)
	shader:sampler("s_base"):texture(t_base):clamp():f_trilinear()
end
