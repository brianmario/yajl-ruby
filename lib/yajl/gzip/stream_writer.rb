module Yajl
  module Gzip
    # Wraper around the Zlib::GzipWriter class
    class StreamWriter < ::Zlib::GzipWriter
      # A helper method for one-off encoding to a gzip-compressed stream
      #
      # Look up Yajl::Encoder#encode for parameter documentation
      def self.encode(obj, io)
        writer = new(io)
        Yajl::Encoder.new.encode(obj, writer)
        # Writes the rest, and leaves the IO open.
        writer.finish
        nil
      end
    end
  end
end