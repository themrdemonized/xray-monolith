function normal(shader, t_base, t_second, t_detail)
	shader:begin("hud_font","font")
		:blend(true,blend.srcalpha,blend.invsrcalpha)
		:zb(false,false)
		:aref(true,32)
	shader:dx10texture("s_base", t_base)
	shader:dx10sampler("smp_base"):clamp()
end
