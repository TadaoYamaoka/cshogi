import os
import platform
import sys
from setuptools import setup
from Cython.Build import build_ext, cythonize
from setuptools import Extension


class MyBuildExt(build_ext):
    def build_extensions(self):
        if self.compiler.compiler_type in ("unix", "mingw32", "cygwin"):
            machine = platform.machine().lower()
            for e in self.extensions:
                e.extra_compile_args.extend(
                    [
                        "-std=c++17",
                        "-Wno-enum-constexpr-conversion",
                        # mingw32 の既定は -O1 で、NDEBUG も付かない (assert が残って遅くなる)
                        "-O3",
                        "-DNDEBUG",
                    ]
                )

                if machine == "x86_64" or machine == "amd64":
                    # AMD64/x86_64
                    e.extra_compile_args.extend(
                        [
                            # HAVE_AVX2 は、ここの設定に合わせて common.hpp が決める
                            "-march=" + os.environ.get("CSHOGI_MARCH", "native"),
                        ]
                    )
                elif machine == "aarch64":
                    # ARM Linux
                    e.extra_compile_args.extend([
                        "-mcpu=generic",
                    ])
                elif machine == "arm64":
                    # Apple Silicon
                    e.extra_compile_args.extend([
                        "-mcpu=apple-m1",
                    ])
                if self.compiler.compiler_type == "mingw32" and "MSC v." in sys.version:
                    # python.org の Python 用: libstdc++ などの DLL を不要にする
                    e.extra_link_args.append("-static")
        elif self.compiler.compiler_type == "msvc":
            for e in self.extensions:
                e.extra_compile_args.extend(
                    [
                        "/std:c++17",
                        "/arch:AVX2",
                    ]
                )

        super(MyBuildExt, self).build_extensions()

    def finalize_options(self):
        super(MyBuildExt, self).finalize_options()
        # CSHOGI_MARCH などを変えても build フォルダの古い結果が使われるので、必ずコンパイルし直す
        self.force = True
        try:
            __builtins__.__NUMPY_SETUP__ = False
        except:
            import builtins

            builtins.__NUMPY_SETUP__ = False

        import numpy

        self.include_dirs.append(numpy.get_include())


ext_modules = [
    Extension(
        "cshogi._cshogi",
        sources=[
            "cshogi/_cshogi.pyx",
            "src/bitboard.cpp",
            "src/common.cpp",
            "src/generateMoves.cpp",
            "src/hand.cpp",
            "src/init.cpp",
            "src/move.cpp",
            "src/mt64bit.cpp",
            "src/position.cpp",
            "src/search.cpp",
            "src/square.cpp",
            "src/usi.cpp",
            "src/book.cpp",
            "src/dfpn.cpp",
            "src/osl_dfpn.cpp",
        ],
        language="c++",
        include_dirs=["src"],
        define_macros=[
            ("HAVE_SSE4", None),
            ("HAVE_SSE42", None),
        ],
    ),
    Extension(
        "cshogi.gym_shogi.envs.shogi_env",
        sources=["cshogi/gym_shogi/envs/shogi_env.pyx"],
        language="c++",
    ),
    Extension(
        "cshogi.gym_shogi.envs.shogi_vec_env",
        sources=["cshogi/gym_shogi/envs/shogi_vec_env.pyx"],
        language="c++",
    ),
]


packages = [
    "cshogi",
    "cshogi.dlshogi",
    "cshogi.gym_shogi",
    "cshogi.gym_shogi.envs",
    "cshogi.usi",
    "cshogi.web",
]

package_data = {"": ["*"], "cshogi.web": ["static/*", "templates/*"]}

extras_require = {
    ':python_version >= "3.12" and python_version < "3.13"': ["numpy>=1.26.0,<1.27.0"],
    ':python_version >= "3.13" and python_version < "4.0"': ["numpy>=2.1.0"],
    ':python_version >= "3.10" and python_version < "3.12"': ["numpy"],
    "web": ["flask", "portpicker"],
}

setup_kwargs = {
    "name": "cshogi",
    "version": "1.3.4",
    "description": "A fast Python shogi library",
    "long_description": None,
    "author": "Tadao Yamaoka",
    "author_email": "tadaoyamaoka@gmail.com",
    "maintainer": "Tadao Yamaoka",
    "maintainer_email": "tadaoyamaoka@gmail.com",
    "url": "https://github.com/TadaoYamaoka/cshogi",
    "packages": packages,
    "package_data": package_data,
    "extras_require": extras_require,
    "python_requires": ">=3.10",
    "ext_modules": cythonize(ext_modules, language_level="3"),
    "cmdclass": {"build_ext": MyBuildExt},
}

setup_kwargs["version"] += "+native"

setup(**setup_kwargs)
