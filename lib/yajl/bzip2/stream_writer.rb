module Yajl
  module Bzip2
    # A wrapper around the Bzip2::Writer class for easier JSON stream encoding
    class StreamWriter < ::Bzip2::Writer

      # A helper method for encoding to a bzip2-compressed stream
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