require File.expand_path(File.dirname(__FILE__) + '/../spec_helper.rb')
require 'yajl/deflate'
require 'yajl/gzip'

describe Yajl::Deflate::StreamReader do
  it "reads each compressed chunk once when no output buffer is supplied" do
    json = '{"a":"雪"}'
    reader = described_class.new(StringIO.new(Zlib::Deflate.deflate(json)), Zlib::MAX_WBITS)
    begin
      expect(reader.read(0)).to eq("")
      expect(reader.read).to eq(json.b)
    ensure
      reader.close
    end
  end

  describe ".parse" do
    let(:json) { '{"a":1}' }
    let(:zlib_stream) { Zlib::Deflate.deflate(json) }

    # A raw deflate stream has no zlib header, so it only inflates when the
    # window bits given to .parse actually reach Zlib::Inflate.
    let(:raw_stream) do
      deflate = Zlib::Deflate.new(Zlib::DEFAULT_COMPRESSION, -Zlib::MAX_WBITS)
      begin
        deflate.deflate(json, Zlib::FINISH)
      ensure
        deflate.close
      end
    end

    it "keeps reading when a compressed chunk has not produced any JSON bytes yet" do
      expect(described_class.parse(zlib_stream, {}, 1)).to eq("a" => 1)
      expect(described_class.parse(raw_stream, {deflate_options: -Zlib::MAX_WBITS}, 1)).to eq("a" => 1)
    end

    it "delivers complete records even when the zlib header spans reads" do
      records = []
      stream = StringIO.new(Zlib::Deflate.deflate(json * 2))
      described_class.parse(stream, {symbolize_keys: true}, 2) { |value| records << value }
      expect(records).to eq([{a: 1}, {a: 1}])
    end

    context "with a String input and an Integer options argument" do
      it "inflates and parses the input" do
        expect(described_class.parse(zlib_stream, Zlib::MAX_WBITS)).to eq("a" => 1)
      end

      it "passes the Integer through to Zlib::Inflate as the window bits" do
        expect(described_class.parse(raw_stream, -Zlib::MAX_WBITS)).to eq("a" => 1)
      end
    end

    context "with a String input and a Hash options argument" do
      it "passes :deflate_options through to Zlib::Inflate as the window bits" do
        expect(described_class.parse(raw_stream, :deflate_options => -Zlib::MAX_WBITS)).to eq("a" => 1)
      end

      it "passes the remaining options through to the parser" do
        options = { :deflate_options => -Zlib::MAX_WBITS, :symbolize_keys => true }

        expect(described_class.parse(raw_stream, options)).to eq(:a => 1)
      end
    end
  end
end

describe Yajl::Gzip::StreamReader do
  it "returns what it read when no output buffer is supplied" do
    compressed = StringIO.new
    writer = Zlib::GzipWriter.new(compressed)
    writer.write('{"a":1}')
    writer.close

    reader = described_class.new(StringIO.new(compressed.string))
    expect(reader.read(3)).to eq('{"a')
    expect(reader.read).to eq('":1}')
    reader.close
  end
end
