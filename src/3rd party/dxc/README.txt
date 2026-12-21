DirectX Shader Compiler API headers (dxcapi.h, WinAdapter.h)

Source:   https://github.com/microsoft/DirectXShaderCompiler (include/dxc/)
Taken from the Vulkan SDK 1.4.350.0 (Include/dxc/), which ships dxcompiler.dll
1.9.0.5347. The files are unmodified apart from CRLF converted to LF.
License:  University of Illinois/NCSA Open Source License, as stated in each
          file's banner. LICENSE.TXT here is the license section of the
          upstream LICENSE.TXT
          (https://github.com/microsoft/DirectXShaderCompiler/blob/main/LICENSE.TXT).
          The upstream file also lists licenses of DXC's own third-party code
          (miniz, ConvertUTF, MD5 and others); none of that code is in these
          headers.

Only the headers are vendored: the R5 renderer and the shader validator compile
against them instead of the Vulkan SDK's Include directory. The runtime still
loads dxcompiler.dll, which comes from the Vulkan SDK or any DXC release of the
same or a newer API level.
