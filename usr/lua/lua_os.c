#include "mem.h"
#include "sysapi.h"
#include "uconst.h"
#include "uenv.h"
#include "uinput.h"
#include "uio.h"
#include "uprintf.h"
#include "ustring.h"
#include "vendor/lua.h"

#define LUA_FILE_LIMIT (8U * 1024U * 1024U)
#define LUA_LINE_LIMIT 4096
#define LUA_RUN_ARGS 32

typedef struct
{
    int fd;
    int failed;
    char buffer[4096];
} file_reader_t;

typedef struct
{
    const char *text;
    size_t size;
} string_reader_t;

static void *lua_allocate(void *unused, void *ptr, size_t old_size, size_t new_size)
{
    (void)unused;
    (void)old_size;
    if (new_size == 0)
    {
        free(ptr);
        return NULL;
    }
    return realloc(ptr, new_size);
}

static const char *file_chunk(lua_State *L, void *context, size_t *size)
{
    (void)L;
    file_reader_t *reader = context;
    ssize_t count = read(reader->fd, reader->buffer, sizeof(reader->buffer));
    if (count < 0)
        reader->failed = 1;
    *size = count > 0 ? (size_t)count : 0;
    return count > 0 ? reader->buffer : NULL;
}

static const char *string_chunk(lua_State *L, void *context, size_t *size)
{
    (void)L;
    string_reader_t *reader = context;
    *size = reader->size;
    reader->size = 0;
    return *size ? reader->text : NULL;
}

static int error_pair(lua_State *L, const char *message)
{
    lua_pushnil(L);
    lua_pushstring(L, message);
    return 2;
}

static int builtin_print(lua_State *L)
{
    int count = lua_gettop(L);
    for (int i = 1; i <= count; i++)
    {
        if (i > 1 && u_write_all(1, "\t", 1) != 1)
            goto write_error;
        size_t size;
        const char *value = lua_tolstring(L, i, &size);
        if (!value)
        {
            int type = lua_type(L, i);
            if (type == LUA_TBOOLEAN)
                value = lua_toboolean(L, i) ? "true" : "false";
            else
                value = lua_typename(L, type);
            size = strlen(value);
        }
        if (u_write_all(1, value, size) != (ssize_t)size)
            goto write_error;
    }
    if (u_write_all(1, "\n", 1) != 1)
        goto write_error;
    return 0;

write_error:
    lua_pushliteral(L, "print: write failed");
    return lua_error(L);
}

static int builtin_type(lua_State *L)
{
    lua_pushstring(L, lua_typename(L, lua_type(L, 1)));
    return 1;
}

static int builtin_tostring(lua_State *L)
{
    if (lua_isstring(L, 1))
    {
        lua_pushvalue(L, 1);
        return 1;
    }
    int type = lua_type(L, 1);
    if (type == LUA_TBOOLEAN)
        lua_pushstring(L, lua_toboolean(L, 1) ? "true" : "false");
    else
        lua_pushstring(L, lua_typename(L, type));
    return 1;
}

static int builtin_tonumber(lua_State *L)
{
    if (lua_type(L, 1) == LUA_TNUMBER)
        lua_pushvalue(L, 1);
    else if (lua_isnumber(L, 1))
        lua_pushnumber(L, lua_tonumber(L, 1));
    else
        lua_pushnil(L);
    return 1;
}

static int builtin_assert(lua_State *L)
{
    if (lua_toboolean(L, 1))
        return lua_gettop(L);
    lua_pushstring(L, lua_isstring(L, 2) ? lua_tostring(L, 2) : "assertion failed");
    return lua_error(L);
}

static int builtin_error(lua_State *L)
{
    if (lua_gettop(L) == 0)
        lua_pushstring(L, "error");
    return lua_error(L);
}

static int builtin_next(lua_State *L)
{
    lua_settop(L, 2);
    if (lua_next(L, 1))
        return 2;
    lua_pushnil(L);
    return 1;
}

static int builtin_pairs(lua_State *L)
{
    if (lua_type(L, 1) != LUA_TTABLE)
        return error_pair(L, "pairs: expected table");
    lua_pushcfunction(L, builtin_next);
    lua_pushvalue(L, 1);
    lua_pushnil(L);
    return 3;
}

static int ipairs_next(lua_State *L)
{
    lua_Integer next = lua_tointeger(L, 2) + 1;
    if (lua_geti(L, 1, next) == LUA_TNIL)
        return 0;
    lua_pushinteger(L, next);
    lua_insert(L, -2);
    return 2;
}

static int builtin_ipairs(lua_State *L)
{
    if (lua_type(L, 1) != LUA_TTABLE)
        return error_pair(L, "ipairs: expected table");
    lua_pushcfunction(L, ipairs_next);
    lua_pushvalue(L, 1);
    lua_pushinteger(L, 0);
    return 3;
}

static int string_len(lua_State *L)
{
    size_t length;
    if (!lua_tolstring(L, 1, &length))
        return error_pair(L, "string.len: expected string");
    lua_pushinteger(L, (lua_Integer)length);
    return 1;
}

static lua_Integer string_position(lua_Integer requested, size_t length)
{
    if (requested < 0)
    {
        lua_Integer count = (lua_Integer)length;
        return requested < -count ? 0 : count + requested + 1;
    }
    return requested;
}

static int string_sub(lua_State *L)
{
    size_t length;
    const char *value = lua_tolstring(L, 1, &length);
    if (!value || !lua_isinteger(L, 2) || (lua_gettop(L) >= 3 && !lua_isinteger(L, 3)))
        return error_pair(L, "string.sub: expected string and integer index");
    lua_Integer first = string_position(lua_tointeger(L, 2), length);
    lua_Integer last = lua_gettop(L) >= 3 ? string_position(lua_tointeger(L, 3), length)
                                          : (lua_Integer)length;
    if (first < 1)
        first = 1;
    if (last > (lua_Integer)length)
        last = (lua_Integer)length;
    if (last < first)
        lua_pushliteral(L, "");
    else
        lua_pushlstring(L, value + first - 1, (size_t)(last - first + 1));
    return 1;
}

static int string_find(lua_State *L)
{
    size_t length, pattern_length;
    const char *value = lua_tolstring(L, 1, &length);
    const char *pattern = lua_tolstring(L, 2, &pattern_length);
    if (!value || !pattern || (lua_gettop(L) >= 3 && !lua_isinteger(L, 3)))
        return error_pair(L, "string.find: expected strings and optional integer index");
    lua_Integer first = lua_gettop(L) >= 3 ? lua_tointeger(L, 3) : 1;
    first = string_position(first, length);
    if (first < 1)
        first = 1;
    for (size_t i = (size_t)(first - 1); i <= length; i++)
    {
        if (pattern_length <= length - i &&
            memcmp(value + i, pattern, pattern_length) == 0)
        {
            lua_pushinteger(L, (lua_Integer)i + 1);
            lua_pushinteger(L, (lua_Integer)(i + pattern_length));
            return 2;
        }
    }
    lua_pushnil(L);
    return 1;
}

static int table_insert(lua_State *L)
{
    if (lua_type(L, 1) != LUA_TTABLE)
        return error_pair(L, "table.insert: expected table");
    int args = lua_gettop(L);
    if (args != 2 && args != 3)
        return error_pair(L, "table.insert: expected value or index and value");
    if (args == 3 && !lua_isinteger(L, 2))
        return error_pair(L, "table.insert: expected integer index");
    lua_Integer length = (lua_Integer)lua_rawlen(L, 1);
    lua_Integer position = args == 3 ? lua_tointeger(L, 2) : length + 1;
    if (position < 1 || position > length + 1)
        return error_pair(L, "table.insert: index out of range");
    for (lua_Integer i = length + 1; i > position; i--)
    {
        lua_geti(L, 1, i - 1);
        lua_seti(L, 1, i);
    }
    lua_pushvalue(L, args);
    lua_seti(L, 1, position);
    return 0;
}

static int os_read(lua_State *L)
{
    const char *path = lua_tostring(L, 1);
    if (!path)
        return error_pair(L, "read: expected path");
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return error_pair(L, "read: cannot open file");
    size_t capacity = 4096, used = 0;
    char *data = malloc(capacity);
    if (!data)
    {
        close(fd);
        return error_pair(L, "read: out of memory");
    }
    int failed = 0;
    for (;;)
    {
        if (used == capacity)
        {
            if (capacity == LUA_FILE_LIMIT)
            {
                char extra;
                ssize_t more = read(fd, &extra, 1);
                if (more != 0)
                    failed = more < 0 ? 1 : 2;
                break;
            }
            size_t next_capacity = capacity * 2;
            if (next_capacity > LUA_FILE_LIMIT)
                next_capacity = LUA_FILE_LIMIT;
            char *next = realloc(data, next_capacity);
            if (!next)
            {
                failed = 3;
                break;
            }
            data = next;
            capacity = next_capacity;
        }
        ssize_t count = read(fd, data + used, capacity - used);
        if (count < 0)
        {
            failed = 1;
            break;
        }
        if (count == 0)
            break;
        used += (size_t)count;
    }
    close(fd);
    if (failed)
    {
        free(data);
        return error_pair(L, failed == 1   ? "read: I/O error"
                             : failed == 2 ? "read: file exceeds 8 MiB"
                                           : "read: out of memory");
    }
    lua_pushlstring(L, data, used);
    free(data);
    return 1;
}

static int os_write(lua_State *L)
{
    const char *path = lua_tostring(L, 1);
    size_t length = 0;
    const char *data = lua_tolstring(L, 2, &length);
    if (!path || !data)
        return error_pair(L, "write: expected path and data");
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return error_pair(L, "write: cannot open file");
    ssize_t written = u_write_all(fd, data, length);
    int closed = close(fd);
    if (written != (ssize_t)length || closed < 0)
        return error_pair(L, "write: short write or close failed");
    lua_pushinteger(L, (lua_Integer)written);
    return 1;
}

static int os_listdir(lua_State *L)
{
    const char *path = lua_tostring(L, 1);
    if (!path)
        return error_pair(L, "listdir: expected path");
    int fd = open(path, O_RDONLY | O_DIRECTORY, 0);
    if (fd < 0)
        return error_pair(L, "listdir: cannot open directory");
    lua_newtable(L);
    int index = 1, failed = 0;
    _Alignas(dirent_t) char record[4096];
    for (;;)
    {
        int bytes = getdent(fd, (dirent_t *)record, sizeof(record));
        if (bytes <= 0) {
            if (bytes < 0) failed = 2;
            break;
        }
        dirent_t *entry = (dirent_t *)record;
        size_t header = offsetof(dirent_t, d_name);
        if (entry->d_reclen <= header || entry->d_reclen != bytes)
        {
            failed = 1;
            break;
        }
        size_t bound = entry->d_reclen - header;
        size_t length = 0;
        while (length < bound && entry->d_name[length])
            length++;
        if (!length || length == bound)
        {
            failed = 1;
            break;
        }
        lua_pushlstring(L, entry->d_name, length);
        lua_seti(L, -2, index++);
    }
    close(fd);
    if (failed)
    {
        lua_pop(L, 1);
        return error_pair(L, failed == 2 ? "listdir: read failed" :
                                   "listdir: invalid directory entry");
    }
    return 1;
}

static int resolve_command(const char *command, char path[USER_PATH_MAX_BYTES])
{
    if (strchr(command, '/'))
    {
        if (!u_copy_string(path, USER_PATH_MAX_BYTES, command))
            return -1;
        return 0;
    }
    const char *paths = getenv("PATH");
    char fallback[128];
    if (!paths || !*paths)
    {
        const char *root = getenv("OS_ROOT");
        if (!root || root[0] != '/' ||
            u_format(fallback, sizeof(fallback), "%s/bin", root) >=
            sizeof(fallback))
            paths = "/root/os/bin";
        else
            paths = fallback;
    }
    while (*paths)
    {
        const char *end = strchr(paths, ':');
        if (!end)
            end = paths + strlen(paths);
        size_t prefix = (size_t)(end - paths);
        size_t name = strlen(command);
        if (prefix + name + 2 < USER_PATH_MAX_BYTES && prefix)
        {
            memcpy(path, paths, prefix);
            path[prefix] = '/';
            memcpy(path + prefix + 1, command, name + 1);
            int fd = open(path, O_RDONLY, 0);
            if (fd >= 0)
            {
                close(fd);
                return 0;
            }
        }
        paths = *end ? end + 1 : end;
        if (!*end)
            break;
    }
    return -1;
}

static int os_run(lua_State *L)
{
    int count = lua_gettop(L);
    if (count < 1 || count >= LUA_RUN_ARGS)
        return error_pair(L, "run: expected command and at most 30 arguments");
    const char *command = lua_tostring(L, 1);
    if (!command)
        return error_pair(L, "run: expected command string");
    char path[USER_PATH_MAX_BYTES];
    if (resolve_command(command, path))
        return error_pair(L, "run: command not found");
    char *args[LUA_RUN_ARGS] = {0};
    args[0] = (char *)command;
    for (int i = 1; i < count; i++)
    {
        args[i] = (char *)lua_tostring(L, i + 1);
        if (!args[i])
            return error_pair(L, "run: arguments must be strings");
    }
    int pid = fork();
    if (pid < 0)
        return error_pair(L, "run: fork failed");
    if (pid == 0)
    {
        execv(path, args);
        exit(127);
    }
    int status;
    if (waitpid(pid, &status) < 0)
        return error_pair(L, "run: wait failed");
    lua_pushinteger(L, status);
    return 1;
}

static int os_exit(lua_State *L)
{
    int status = 0;
    if (lua_gettop(L) > 0)
    {
        if (!lua_isinteger(L, 1))
            return error_pair(L, "exit: expected integer status");
        status = (int)lua_tointeger(L, 1);
    }
    exit(status);
}

static void register_function(lua_State *L, const char *name, lua_CFunction function)
{
    lua_pushcfunction(L, function);
    lua_setglobal(L, name);
}

static void register_functions(lua_State *L)
{
    register_function(L, "print", builtin_print);
    register_function(L, "type", builtin_type);
    register_function(L, "tostring", builtin_tostring);
    register_function(L, "tonumber", builtin_tonumber);
    register_function(L, "assert", builtin_assert);
    register_function(L, "error", builtin_error);
    register_function(L, "next", builtin_next);
    register_function(L, "pairs", builtin_pairs);
    register_function(L, "ipairs", builtin_ipairs);
    lua_newtable(L);
    lua_pushcfunction(L, string_len);
    lua_setfield(L, -2, "len");
    lua_pushcfunction(L, string_sub);
    lua_setfield(L, -2, "sub");
    lua_pushcfunction(L, string_find);
    lua_setfield(L, -2, "find");
    lua_setglobal(L, "string");
    lua_newtable(L);
    lua_pushcfunction(L, table_insert);
    lua_setfield(L, -2, "insert");
    lua_setglobal(L, "table");
    lua_newtable(L);
    lua_pushcfunction(L, os_read);
    lua_setfield(L, -2, "read");
    lua_pushcfunction(L, os_write);
    lua_setfield(L, -2, "write");
    lua_pushcfunction(L, os_listdir);
    lua_setfield(L, -2, "listdir");
    lua_pushcfunction(L, os_run);
    lua_setfield(L, -2, "run");
    lua_pushcfunction(L, os_exit);
    lua_setfield(L, -2, "exit");
    lua_setglobal(L, "osx");
}

static int execute(lua_State *L, int loaded)
{
    if (loaded == LUA_OK)
        loaded = lua_pcall(L, 0, 0, 0);
    if (loaded != LUA_OK)
    {
        size_t length;
        const char *message = lua_tolstring(L, -1, &length);
        if (message)
        {
            u_write_all(2, "lua: ", 5);
            u_write_all(2, message, length);
            u_write_all(2, "\n", 1);
        }
        lua_pop(L, 1);
        return 1;
    }
    return 0;
}

int main(char *argv[])
{
    if (argv && argv[0] && argv[1])
    {
        u_write_all(2, "usage: lua [script.lua]\n", 24);
        return 2;
    }
    lua_State *L = lua_newstate(lua_allocate, NULL);
    if (!L)
    {
        u_write_all(2, "lua: out of memory\n", 19);
        return 1;
    }
    register_functions(L);
    int result = 0;
    if (argv && argv[0])
    {
        int fd = open(argv[0], O_RDONLY, 0);
        if (fd < 0)
        {
            u_write_all(2, "lua: cannot open script\n", 24);
            result = 1;
        }
        else
        {
            file_reader_t reader = {.fd = fd};
            int loaded = lua_load(L, file_chunk, &reader, argv[0], "t");
            if (reader.failed)
            {
                lua_pop(L, 1);
                u_write_all(2, "lua: script read failed\n", 24);
                result = 1;
            }
            else
                result = execute(L, loaded);
            close(fd);
        }
    }
    else
    {
        stat_t input;
        int interactive = fstat(0, &input) == 0 && (input.mode & S_IFMT) == S_IFCHR;
        input_line_reader_t reader = {.fd = 0, .read_size = interactive ? 0 : 1};
        char *line = malloc(LUA_LINE_LIMIT);
        if (!line)
            result = 1;
        else
            for (;;)
            {
                if (interactive)
                    u_write_all(1, "lua> ", 5);
                int next = input_line_next(&reader, line, LUA_LINE_LIMIT);
                if (next == INPUT_LINE_EOF)
                    break;
                if (next != INPUT_LINE_READY)
                {
                    u_write_all(2, "lua: input error or line too long\n", 34);
                    result = 1;
                    if (next == INPUT_LINE_ERROR)
                        break;
                    continue;
                }
                string_reader_t chunk = {.text = line, .size = strlen(line)};
                if (execute(L, lua_load(L, string_chunk, &chunk, "=stdin", "t")))
                    result = 1;
            }
        free(line);
    }
    lua_close(L);
    return result;
}
