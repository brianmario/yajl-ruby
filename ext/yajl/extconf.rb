require 'mkmf'
require 'rbconfig'

append_cflags(%w[-Wall -funroll-loops -Wno-declaration-after-statement])
$CFLAGS << ' -Werror-implicit-function-declaration -Wextra -O0 -ggdb3' if ENV['DEBUG']

# The headers of some Rubies before 3.2 can't be used in C23, the default since GCC 15.
define_method = 'VALUE f(VALUE v) { return v; } void g(void) { rb_define_singleton_method(rb_cObject, "f", f, 0); }'
$CFLAGS << ' -std=gnu11' if !try_compile(define_method) && try_compile(define_method, '-std=gnu11')

if ENV['SANITIZE']
  $CFLAGS << ' -fsanitize=address'
  $LDFLAGS << ' -fsanitize=address'
end

# Faster ways to build the parsed objects, where this Ruby has them.
# 2.6 exports rb_hash_bulk_insert but doesn't declare it in its public headers.
have_func('rb_hash_bulk_insert', 'ruby.h') if RUBY_VERSION >= '2.7'
have_func('rb_hash_new_capa', 'ruby.h')
if have_func('rb_enc_interned_str', 'ruby/encoding.h') && have_header('ruby/ractor.h')
  have_func('rb_ractor_local_storage_ptr_newkey', 'ruby/ractor.h')
end

create_makefile('yajl/yajl')
