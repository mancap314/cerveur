/* A program built against an installed cerveur (CI: "Build systems" job), as
   a user's would be: #include <cerveur/server.h>, link with the library. */
#include <cerveur/server.h>

static void hello(http_ctx* x) {
    http_str name = http_param(x, "name");
    http_respondf(x, 200, "text/plain", "Hello, %.*s!\n", (int)name.len, name.ptr);
}

static const http_route routes[] = {
    {"GET", "/hello/:name", hello},
    {0},
};

int main(int argc, char** argv) { return http_server_main(argc, argv, routes); }
