require_relative '../spec_helper'

describe "UTF-8 validation" do
  # Place the sequence in each lane of a block and across block boundaries.
  def padded_strings(bytes)
    16.times do |i|
      yield ('é' * 8 + 'a' * i).b + bytes.b + ('界' * 12).b
    end
  end

  def parse_split(json, at)
    values = []
    parser = Yajl::Parser.new
    parser.on_parse_complete = proc { |value| values << value }
    parser << json.byteslice(0, at)
    parser << json.byteslice(at..-1)
    values
  end

  it "handles UTF-8 boundaries in keys and values next to JSON escapes" do
    limits = [0x80, 0x7ff, 0x800, 0xd7ff, 0xe000, 0xffff, 0x10000, 0x10ffff].pack('U*')
    padded_strings(limits) do |bytes|
      text = bytes.force_encoding('UTF-8')
      json = %({"#{text}":"#{text}\\n🌍"})
      expected = {text => "#{text}\n🌍"}
      expect(Yajl::Parser.parse(json)).to eq(expected)
      expect(Yajl::Parser.parse(StringIO.new(json), {}, 17)).to eq(expected)
      expect(Yajl::Projector.new(StringIO.new(json), 31).project(nil)).to eq(expected)
    end
  end

  it "resumes at every byte of a split multibyte string or escape" do
    text = 'é界🌍' * 6
    json = %(["#{text}\\t#{text}"])
    (1...json.bytesize).each do |at|
      expect(parse_split(json, at)).to eq([["#{text}\t#{text}"]])
    end
  end

  it "keeps the legacy structural check for overlong, surrogate and out-of-range bytes" do
    ["\xc0\x80", "\xc1\xbf", "\xe0\x9f\xbf", "\xed\xa0\x80",
     "\xf0\x8f\xbf\xbf", "\xf4\x90\x80\x80", "\xf7\xbf\xbf\xbf"].each do |sequence|
      padded_strings(sequence) do |bytes|
        json = '"'.b + bytes + '"'
        expect(Yajl::Parser.parse(json).b).to eq(bytes)
        expect(Yajl::Parser.parse(StringIO.new(json), {check_utf8: true}, 1).b).to eq(bytes)
      end
    end
  end

  it "rejects malformed bytes even in skipped values and honors check_utf8 false" do
    ["\x80", "\xc2x", "\xe2\x82x", "\xf0\x90\x80x", "\xf8", "\xff"].each do |sequence|
      padded_strings(sequence) do |bytes|
        json = '{"x":"'.b + bytes + '"}'
        expect { Yajl::Parser.parse(json) }.to raise_error(Yajl::ParseError)
        expect { Yajl::Parser.parse(StringIO.new(json), {}, 17) }.to raise_error(Yajl::ParseError)
        expect { Yajl::Projector.new(StringIO.new(json)).project({}) }.to raise_error(Yajl::ParseError)
        expect(Yajl::Parser.parse(json, check_utf8: false)['x'].b).to eq(bytes)
        expect(Yajl::Parser.new(check_utf8: false).parse(StringIO.new(json), 7)['x'].b).to eq(bytes)
      end
    end
  end

  it "stops at escapes, controls and closing quotes even inside a sequence" do
    ["\xc2", "\xe2\x82", "\xf0\x90\x80"].each do |partial|
      prefix = ('"' + '界' * 10).b + partial.b
      ['"', '\n"', "\x01\""].each do |suffix|
        json = prefix + suffix
        expect { Yajl::Parser.parse(json) }.to raise_error(Yajl::ParseError)
        expect { parse_split(json, prefix.bytesize) }.to raise_error(Yajl::ParseError)
      end
    end
  end
end
