#include "common.h"
#include "font_cell.h"

v2p_font main(v_font I)
{
	v2p_font O;

	I.P.xy += 0.5f;

	O.HPos.x = I.P.x * screen_res.z * 2 - 1;
	O.HPos.y = (I.P.y * screen_res.w * 2 - 1) * -1;
	O.HPos.zw = I.P.zw;

	O.Tex0 = I.Tex0;
	O.Cell = I.Cell;
	O.Color = I.Color.bgra;

	return O;
}
