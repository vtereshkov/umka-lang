set opts=/nologo /O2 /MT
set sourcefiles=umka_api.c umka_common.c umka_compiler.c umka_const.c umka_decl.c umka_expr.c umka_gen.c umka_ident.c umka_lexer.c umka_runtime.c umka_stmt.c umka_types.c umka_vm.c
if "%1"=="-gpu" (
    set opts=%opts% /DUMKA_OPENCL
    set sourcefiles=%sourcefiles% ..\gpu\umka_opencl.c ..\gpu\umka_opencl_launch.c
)

cd src

cl %opts% /LD /Felibumka.dll /DUMKA_BUILD /DUMKA_EXT_LIBS %sourcefiles%
lib /nologo /out:libumka_static.lib *.obj

cl %opts% /Feumka.exe umka.c libumka.lib

del *.obj
cd ..

mkdir umka_windows_msvc

move /y src\libumka* umka_windows_msvc
move /y src\umka.exe umka_windows_msvc
copy src\umka_api.h umka_windows_msvc
copy LICENSE umka_windows_msvc

for %%d in (examples doc editors) do xcopy /e /i /q /y %%d umka_windows_msvc\%%d
