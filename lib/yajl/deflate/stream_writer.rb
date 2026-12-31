module Yajl
  module Deflate
    # A wrapper around the Zlib::Deflate class for easier JSON stream parsing
    class StreamWriter < ::Zlib::Deflate

      # A helper method to allow use similar to IO#write. The compressed data is kept until #finish returns it.
      def write(str)
        self << str
        str.size unless str.nil?
      end

      # A helper method for one-off encoding to a deflate-compressed stream
      #
      # Look up Yajl::Encoder#encode for parameter documentation
      def self.encode(obj, io)
        writer = new
        Yajl::Encoder.new.encode(obj, writer)
        io.write(writer.finish)
        nil
      end
    end
  end
end