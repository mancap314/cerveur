# A project using an installed cerveur through find_package (CI checks it).
cmake_minimum_required(VERSION 3.16)
project(cerveur_consumer C)
find_package(cerveur 0.2 REQUIRED)
add_executable(app app.c)
target_link_libraries(app PRIVATE cerveur::cerveur)
