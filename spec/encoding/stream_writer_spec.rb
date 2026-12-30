# encoding: UTF-8
require File.expand_path(File.dirname(__FILE__) + '/../spec_helper.rb')
begin
  require 'yajl/bzip2'
rescue
  warn "Couldn't load yajl/bzip2, maybe you don't have bzip2-ruby installed? Continuing without running bzip2 specs."
end
require 'yajl/gzip'
require 'yajl/deflate'
require 'stringio'

describe "Encoding to compressed streams" do
  small = {"a" => [1, "é"]}
  # Compresses to more than the writers hold back.
  large = {"a" => (0...20_000).map { |i| "é#{i * 7919 % 10_007}" }}

  formats = {
    "Gzip" => lambda { |data| Zlib::GzipReader.new(StringIO.new(data)).read },
    "Deflate" => lambda { |data| Zlib::Inflate.inflate(data) }
  }
  formats["Bzip2"] = lambda { |data| ::Bzip2.uncompress(data) } if defined?(Yajl::Bzip2::StreamWriter)

  formats.each do |name, decompress|
    it "should write a complete stream with #{name}::StreamWriter.encode, and leave the IO open" do
      [small, large].each do |object|
        io = StringIO.new("".b)
        expect(Yajl.const_get(name)::StreamWriter.encode(object, io)).to be_nil
        expect(io).not_to be_closed
        expect(decompress.call(io.string).b == Yajl.dump(object).b).to be(true)
      end
    end
  end

  it "should keep all compressed data in a Deflate::StreamWriter until it's finished" do
    writer = Yajl::Deflate::StreamWriter.new
    Yajl::Encoder.new.encode(large, writer)
    expect(Zlib::Inflate.inflate(writer.finish).b == Yajl.dump(large).b).to be(true)
  end
end
