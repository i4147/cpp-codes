chmod +x gen_cmake.sh
./gen_cmake.sh extinfo.cpp
cmake -S . -B build
cmake --build build -j
./build/extinfo --help
cmake --install build --prefix "$PREFIX"
