require 'yajl/yajl'

# = Extras
# We're not going to load these automatically, because you might not need them ;)
#
# require 'yajl/http_stream.rb' unless defined?(Yajl::HttpStream)
# require 'yajl/gzip.rb' unless defined?(Yajl::Gzip)
# require 'yajl/deflate.rb' unless defined?(Yajl::Deflate)
# require 'yajl/bzip2.rb' unless defined?(Yajl::Bzip2)

# = Yajl
#
# Ruby bindings to the excellent Yajl (Yet Another JSON Parser) ANSI C library.
module Yajl

  # Distinguish omitted options from explicit nil without allocating a default Hash.
  def self.load(str_or_io, options = (options_omitted = true), read_bufsize = nil, &block)
    return Parser.parse(str_or_io, &block) if options_omitted
    Parser.parse(str_or_io, options, read_bufsize, &block)
  end

  # For compatibility, has the same signature of Yajl::Encoder.encode
  def self.dump(obj, *args, &block)
    return Encoder.encode(obj, &block) if args.empty?
    Encoder.encode(obj, args, &block)
  end

  class Projector
    def initialize(stream, read_bufsize=4096)
      @stream = stream
      @buffer_size = read_bufsize
    end
  end

  class Parser
    # Yajl::Parser.parse is implemented in C (ext/yajl/yajl_ext.c).
  end

  class Encoder
    # A helper method for encode-and-forget use-cases
    #
    # Examples:
    #   Yajl::Encoder.encode(obj[, io, :pretty => true, :indent => "\t", &block])
    #
    #   output = Yajl::Encoder.encode(obj[, :pretty => true, :indent => "\t", &block])
    #
    # +obj+ is a ruby object to encode to JSON format
    #
    # +io+ is the optional IO stream to encode the ruby object to.
    # If +io+ isn't passed, the resulting JSON string is returned. If +io+ is passed, nil is returned.
    #
    # The +options+ hash allows you to set two encoding options - :pretty and :indent
    #
    # :pretty accepts a boolean and will enable/disable "pretty printing" the resulting output
    #
    # :indent accepts a string and will be used as the indent character(s) during the pretty print process
    #
    # If a block is passed, it will be used as (and work the same as) the +on_progress+ callback
    # Yajl::Encoder.encode is implemented in C (ext/yajl/yajl_ext.c).
  end
end
