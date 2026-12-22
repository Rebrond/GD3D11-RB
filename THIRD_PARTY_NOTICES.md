# Third-party notices

GD3D11 (this repository) is licensed under the GNU GPL v3, see `LICENSE`. It contains or ships the following
third-party components under their own licenses:

| Component | Where | License |
|---|---|---|
| NVIDIA HBAO+ (`GFSDK_SSAO_D3D11.win32.dll`) | release zip, `blobs/libs` | NVIDIA GameWorks Binary SDK EULA, see `GFSDK_SSAO_D3D11.license.txt` |
| AntTweakBar (`AntTweakBar.dll`) | release zip, `blobs/libs`, `D3D11Engine/AntTweakBar.*` | zlib/libpng license |
| assimp (`assimp-vc143-mt.dll`) | release zip, `blobs/libs`, `D3D11Engine/include/assimp` | BSD 3-clause |
| D3DCompiler (`d3dcompiler_47.dll`) | release zip, `blobs/libs` | Microsoft redistributable |
| Microsoft Detours | `D3D11Engine/Detours` | MIT, see `D3D11Engine/Detours/LICENSE.md` |
| DirectXMath, DirectXTK, DirectXMesh, Effects11 (FX11), XAudio2 redist | NuGet packages (`packages.config`) | MIT / Microsoft redistributable |
| Libraries in `D3D11Engine/include/contrib` (clipper, draco, openddlparser, pugixml, rapidjson, utf8cpp, zip, zlib, ...) | source | their license files in the same folders |
| Union gothic-api (Gratt & Union Team) | needed to build `union_plugins/UnionCrashInfo`, not included | BSD 3-clause, notice below |

## Union gothic-api (used by UnionCrashInfo.dll)

Copyright 2025 Gratt & Union Team

Redistribution and use in source and binary forms, with or without modification, are permitted provided that the
following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this list of conditions and the following
   disclaimer.
2. Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the following
   disclaimer in the documentation and/or other materials provided with the distribution.
3. Neither the name of the copyright holder nor the names of its contributors may be used to endorse or promote
   products derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES,
INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
