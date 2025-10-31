# Build Instructions

## Prerequisites

Install the following tools:

```bash
# macOS
brew install cmake

# Ubuntu/Debian
sudo apt-get install cmake build-essential

# CentOS/RHEL
sudo yum install cmake gcc-c++
```

## Building the Project

```bash
# Navigate to project directory
cd minidb

# Create build directory
mkdir build && cd build

# Configure with CMake
cmake ..

# Build
make -j$(nproc)

# This will create:
# - ./minidb              (server executable)
# - ./run_tests           (test executable)
# - ./libminidb_lib.a     (static library)
# - ./libminidb_client.a  (client library)
```

## Running

```bash
# Run the server
./minidb

# Run tests
./run_tests

# Run with specific test filter
./run_tests --gtest_filter=BPlusTreeTest.*
```

## Build Options

```bash
# Debug build (with sanitizers)
cmake -DCMAKE_BUILD_TYPE=Debug ..
make

# Release build (optimized)
cmake -DCMAKE_BUILD_TYPE=Release ..
make

# Build with benchmarks
cmake -DBUILD_BENCHMARKS=ON ..
make
```

## Troubleshooting

### GoogleTest not downloading
If GoogleTest fails to download, check your internet connection or manually install it:

```bash
cd /tmp
git clone https://github.com/google/googletest.git
cd googletest
mkdir build && cd build
cmake ..
make && sudo make install
```

### Compiler errors
Make sure you have a C++17 compatible compiler:
- GCC 7+
- Clang 5+
- MSVC 2017+
